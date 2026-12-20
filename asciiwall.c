/* asciiwall - live ASCII wallpaper for Wayland and X11. Draws a precomputed .asc animation (characters
 * + colours per cell, glyph bitmaps included) as text, on the GPU: each frame uploads one small cell
 * texture and a fragment shader draws every glyph. Build .asc files from any video with asciigrid.py.
 *
 * Wayland (niri, sway, Hyprland, river, ...: compositors with wlr-layer-shell): one click-through
 * background surface per output, the animation centred on each. It draws only when the compositor asks
 * for a frame, so a wallpaper hidden behind windows costs next to nothing.
 * X11: makes its own click-through window at the bottom of the stack and shows the animation centred on
 * every monitor. With --wid it draws inside an existing window instead (xwinwrap, xscreensaver, ...).
 *
 * --sock opens a control socket that understands a little of mpv's JSON IPC:
 *   pause, speed, video-zoom, brightness. Anything else is answered with an error and ignored.
 *
 * --still PICTURE.ppm: the picture your wallpaper program shows underneath. asciiwall starts on that
 * picture, exactly as `swaybg -m fill` draws it, then a fire spreads from --origin and turns it into the
 * text, which starts on the frame that looks most like the picture. kill -USR2 burns the text back into
 * the picture and exits, so the wallpaper underneath takes over without a flash.
 *
 * kill -USR1 saves the next drawn frame to $XDG_RUNTIME_DIR/asciiwall.ppm
 */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#ifdef HAVE_X11
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#endif
#ifdef HAVE_WAYLAND
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include "wlr-layer-shell-protocol.h"
#endif
#if !defined(HAVE_X11) && !defined(HAVE_WAYLAND)
#error "build with -DHAVE_WAYLAND and/or -DHAVE_X11 (the Makefile does this)"
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAXC 8
#define MAXV 16

static volatile sig_atomic_t stop, snap, leave;
static void on_stop(int s) { (void)s; stop = 1; }
static void on_snap(int s) { (void)s; snap = 1; }
static void on_leave(int s) { (void)s; leave = 1; }
static int dirty = 1;                                   /* the screen needs a redraw */
static int drew;                                        /* a frame has reached the screen */

static void save_ppm(int W, int H)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[512], tmp[520];
    if (!dir) { fprintf(stderr, "asciiwall: XDG_RUNTIME_DIR is not set, no snapshot saved\n"); return; }
    snprintf(path, sizeof path, "%s/asciiwall.ppm", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    unsigned char *px = malloc((size_t)W * H * 3);
    FILE *f = px ? fopen(tmp, "wb") : NULL;
    if (f) {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, px);
        fprintf(f, "P6 %d %d 255\n", W, H);
        for (int y = H - 1; y >= 0; y--) fwrite(px + (size_t)y * W * 3, 1, (size_t)W * 3, f);
        if (fclose(f) == 0) rename(tmp, path);
    }
    free(px);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---- tiny IPC server (a subset of mpv's) ---- */
static int lfd = -1, cfd[MAXC], ncl;
static ino_t sock_ino;                          /* only remove the socket if it's still ours */
static int paused;
static double speed = 1, zoom = 0, bright = 0;

static double num_after(const char *line, const char *key)
{
    const char *p = strstr(line, key);
    if (!p) return NAN;
    p = strchr(p + strlen(key), ',');
    return p ? atof(p + 1) : NAN;
}
static void handle_line(int fd, const char *line)
{
    const char *ok = "{\"error\":\"success\"}\n", *no = "{\"error\":\"unsupported\"}\n";
    const char *reply = ok;
    double v;
    if (strstr(line, "\"pause\"")) paused = strstr(line, "true") != NULL;
    else if (!isnan(v = num_after(line, "\"speed\""))) speed = fmax(0.05, fmin(4, v));
    else if (!isnan(v = num_after(line, "\"video-zoom\""))) zoom = v;
    else if (!isnan(v = num_after(line, "\"brightness\""))) bright = v;
    else reply = no;                                      /* loadfile, seek, ... */
    if (write(fd, reply, strlen(reply)) < 0) { /* client gone; dropped on next read */ }
}
static void ipc_read(int i)
{
    char buf[4096];
    ssize_t r = read(cfd[i], buf, sizeof buf - 1);
    if (r <= 0) { close(cfd[i]); cfd[i] = cfd[--ncl]; return; }
    buf[r] = 0;
    for (char *s = buf, *e; *s; s = e + 1) {
        if (!(e = strchr(s, '\n'))) { handle_line(cfd[i], s); break; }
        *e = 0;
        handle_line(cfd[i], s);
    }
}

/* ---- shader ---- */
static const char *VS =
    "#version 130\n"
    "void main() {\n"
    "    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);\n"
    "    gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";
static const char *FS =
    "#version 130\n"
    "uniform sampler2D cells;   // r,g,b = cell colour, a = glyph index\n"
    "uniform sampler2D atlas;   // glyph alpha, side by side\n"
    "uniform sampler2D still;   // --still: the picture the text burns in from and back into\n"
    "uniform float fgk[256];    // foreground brightness per glyph\n"
    "uniform ivec2 grid, cell, origin;\n"
    "uniform int winh, ng, smoothc;\n"
    "uniform float zoomf, bgk, flashk, flasha, vivid, gain, curve;\n"
    "uniform ivec4 view;        // this view: x, y, w, h (top-left origin)\n"
    "uniform vec2 stillsz;      // the picture's size in pixels\n"
    "uniform int mode;          // 0 = text, 1 = picture burning into text, 2 = text burning into picture\n"
    "uniform float prog, ttime; // how far the fire has spread (0..1); seconds, for flicker\n"
    "uniform float ign;         // the flare where the fire starts, 0..1\n"
    "uniform vec2 spark;        // where the fire starts, as a fraction of the view\n"
    "out vec4 frag;\n"
    "\n"
    "float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }\n"
    "float noise(vec2 p) {\n"
    "    vec2 i = floor(p), f = fract(p);\n"
    "    f = f * f * (3.0 - 2.0 * f);\n"
    "    return mix(mix(hash(i), hash(i + vec2(1, 0)), f.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), f.x), f.y);\n"
    "}\n"
    "float fbm(vec2 p) {\n"
    "    float s = 0.0, a = 0.5;\n"
    "    for (int i = 0; i < 4; i++) { s += a * noise(p); p = p * 2.03 + 17.0; a *= 0.5; }\n"
    "    return s;\n"
    "}\n"
    "// how far the fire still has to go to reach this pixel: > 0 not yet, < 0 burnt through\n"
    "float front(vec2 px) {\n"
    "    vec2 asp = vec2(float(view.z) / float(view.w), 1.0);\n"
    "    vec2 u = (px - vec2(view.xy)) / vec2(view.zw);\n"
    "    float far = max(max(length(spark * asp), length((vec2(1, 0) - spark) * asp)),\n"
    "                    max(length((vec2(0, 1) - spark) * asp), length((vec2(1) - spark) * asp)));\n"
    "    float d = length((u - spark) * asp) / far;\n"
    "    return d + (fbm(u * asp * 5.0 + 3.7) - 0.5) * 0.32 - mix(-0.25, 1.3, prog);\n"
    "}\n"
    "vec3 text(ivec2 q, float churn) {   // churn: share of characters scrambled\n"
    "    if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, grid * cell))) return vec3(0.0);\n"
    "    ivec2 c = q / cell, g = q - c * cell;\n"
    "    vec2 cc = (vec2(c) + 0.5 - vec2(grid) * 0.5) * zoomf + vec2(grid) * 0.5;\n"
    "    vec4 d = texelFetch(cells, clamp(ivec2(floor(cc)), ivec2(0), grid - 1), 0);\n"
    "    int gi = int(d.a * 255.0 + 0.5);\n"
    "    if (smoothc != 0) {                 // --smooth: colour blended between cell centres, no blocks\n"
    "        vec2 sp = ((vec2(q) + 0.5) / vec2(cell) - vec2(grid) * 0.5) * zoomf + vec2(grid) * 0.5 - 0.5;\n"
    "        ivec2 s0 = ivec2(floor(sp)), hi = grid - 1;\n"
    "        vec2 fr = sp - vec2(s0);\n"
    "        vec3 c00 = texelFetch(cells, clamp(s0, ivec2(0), hi), 0).rgb;\n"
    "        vec3 c10 = texelFetch(cells, clamp(s0 + ivec2(1, 0), ivec2(0), hi), 0).rgb;\n"
    "        vec3 c01 = texelFetch(cells, clamp(s0 + ivec2(0, 1), ivec2(0), hi), 0).rgb;\n"
    "        vec3 c11 = texelFetch(cells, clamp(s0 + ivec2(1, 1), ivec2(0), hi), 0).rgb;\n"
    "        d.rgb = mix(mix(c00, c10, fr.x), mix(c01, c11, fr.x), fr.y);\n"
    "    }\n"
    "    d.rgb = max(mix(vec3(dot(d.rgb, vec3(0.2126, 0.7152, 0.0722))), d.rgb, vivid), 0.0);   // --vivid\n"
    "    float tick = floor(ttime * 22.0);\n"
    "    if (churn > 0.0 && hash(vec2(c) * 1.31 + tick * 7.7) < churn)\n"
    "        gi = 1 + int(hash(vec2(c) + tick) * float(ng - 1));\n"
    "    gi = min(gi, ng - 1);\n"
    "    float ink = texelFetch(atlas, ivec2(gi * cell.x + g.x, g.y), 0).r;\n"
    "    float m = max(max(d.r, d.g), d.b);\n"
    "    vec3 fg = d.rgb / max(m, 0.001) * fgk[gi];\n"
    "    vec3 col = mix(d.rgb * bgk, fg, ink) * gain;\n"
    "    if (curve != 1.0) {                 // --curve: S-curve on brightness around 0.3, hue kept\n"
    "        float l = max(dot(col, vec3(0.2126, 0.7152, 0.0722)), 1e-4), k;\n"
    "        if (l < 0.3) k = 0.3 * pow(l / 0.3, curve);\n"
    "        else k = 1.0 - 0.7 * pow(max(1.0 - l, 0.0) / 0.7, curve);\n"
    "        col *= k / l;\n"
    "    }\n"
    "    return min(col * flashk + flasha, 1.0);\n"
    "}\n"
    "vec3 picture(vec2 px) {             // scaled to fill the view and centred, like swaybg -m fill\n"
    "    float s = max(float(view.z) / stillsz.x, float(view.w) / stillsz.y);\n"
    "    vec2 u = (px - vec2(view.xy) - (vec2(view.zw) - stillsz * s) * 0.5) / (stillsz * s);\n"
    "    return texture(still, u).rgb;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    p.y = winh - 1 - p.y;\n"
    "    ivec2 q = p - origin;\n"
    "    if (mode == 0) { frag = vec4(text(q, 0.0), 1.0); return; }\n"
    "\n"
    "    vec2 px = vec2(p) + 0.5;\n"
    "    float s = front(px);                                   // per pixel: a smooth edge\n"
    "    ivec2 c = (q + cell * 4096) / cell - 4096;\n"
    "    vec2 cmid = vec2(origin + c * cell) + vec2(cell) * 0.5;   // per character (it changes as a whole)\n"
    "    vec3 charred = vec3(0.26, 0.11, 0.06);                 // what's left right next to the flames\n"
    "    vec3 col;\n"
    "    if (s > 0.0) {                                         // not reached yet: heats up and chars\n"
    "        float heat = 1.0 - smoothstep(0.0, 0.11, s);\n"
    "        if (mode == 1) col = picture(px) * mix(vec3(1.0), charred, heat * heat);\n"
    "        else {\n"
    "            float hc = s < 0.2 ? 1.0 - smoothstep(0.0, 0.11, front(cmid)) : 0.0;\n"
    "            col = text(q, hc * 0.85) * mix(vec3(1.0), vec3(1.25, 0.62, 0.32), heat) * (1.0 - 0.55 * heat * heat);\n"
    "        }\n"
    "    } else {                                               // burnt through: settles out of the embers\n"
    "        float fresh = smoothstep(-0.16, 0.0, s);\n"
    "        if (mode == 1) {\n"
    "            float fc = s > -0.24 ? smoothstep(-0.16, 0.0, front(cmid)) : 0.0;\n"
    "            col = text(q, fc) * (1.0 + fresh * vec3(1.1, 0.45, 0.0));   // newborn characters glow hot\n"
    "        } else col = picture(px) * mix(vec3(1.0), charred, fresh * fresh);\n"
    "    }\n"
    "    vec2 dv = (px - vec2(view.xy)) / float(view.w) - spark * vec2(float(view.z) / float(view.w), 1.0);\n"
    "    float d2 = dot(dv, dv), ig = ign * (1.0 - smoothstep(0.08, 0.3, prog));\n"
    "    if (ig > 0.0 && d2 < 0.03)                             // it catches: a flare where the fire starts\n"
    "        col += (vec3(1.0, 0.55, 0.16) * exp(-d2 / 0.0028) * 0.8 + vec3(1.0, 0.9, 0.7) * exp(-d2 / 0.00025)) * ig\n"
    "               * (0.75 + 0.5 * noise(px * 0.05 + vec2(0.0, ttime * 9.0)));\n"
    "    if (s < -0.25 || s > 0.3) { frag = vec4(min(col, 1.0), 1.0); return; }   // far from the fire\n"
    "\n"
    "    float env = smoothstep(0.0, 0.05, prog) * (1.0 - smoothstep(0.95, 1.0, prog));\n"
    "    float flick = 0.7 + 0.6 * noise(px * 0.06 + vec2(0.0, ttime * 7.0));\n"
    "    float a = s / 0.006, b = s / 0.032;\n"
    "    col += (vec3(1.0, 0.86, 0.56) * exp(-a * a) * 1.3 + vec3(1.0, 0.36, 0.05) * exp(-b * b) * 0.6) * flick * env;\n"
    "\n"
    "    vec2 sp = px + vec2(sin(px.y * 0.021 + ttime * 1.7) * 7.0, ttime * 95.0);   // embers drifting up\n"
    "    vec2 id = floor(sp / 22.0), f = fract(sp / 22.0);\n"
    "    float h = hash(id * 0.73 + 5.1);\n"
    "    if (h > 0.74) {\n"
    "        vec2 at = vec2(hash(id + 1.7), hash(id + 9.2)) * 0.7 + 0.15;\n"
    "        float r = length((f - at) * 22.0), e = (s - 0.03) / 0.06;\n"
    "        float tw = 0.55 + 0.45 * sin(ttime * 13.0 + h * 40.0);\n"
    "        col += vec3(1.0, 0.68, 0.28) * (1.0 - smoothstep(0.0, 2.3, r)) * exp(-e * e) * tw * env * 1.5;\n"
    "    }\n"
    "    frag = vec4(min(col, 1.0), 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "asciiwall: shader: %s\n", log);
        exit(1);
    }
    return s;
}

/* ---- drawing, shared by both backends ---- */
static int SC, SR, CW, CHh;                             /* grid size in cells, cell size in pixels */
static GLint u_origin, u_winh, u_view;

/* draw the animation centred in the rectangle x,y,w,h (top-left origin) of a drawable H pixels high */
static void draw_view(int H, int x, int y, int w, int h)
{
    glViewport(x, H - y - h, w, h);
    glUniform1i(u_winh, H);
    glUniform2i(u_origin, x + (w - SC * CW) / 2, y + (h - SR * CHh) / 2);
    glUniform4i(u_view, x, y, w, h);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    drew = 1;
}

/* ---- the --still picture: binary PPM (P6, 8 bit) ---- */
static unsigned char *load_ppm(const char *path, int *w, int *h)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    int v[3], n = 0, c;
    unsigned char *px = NULL;
    if (fgetc(f) != 'P' || fgetc(f) != '6') goto bad;
    while (n < 3) {
        c = fgetc(f);
        if (c == '#') { while ((c = fgetc(f)) != '\n' && c != EOF) {} continue; }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        if (c < '0' || c > '9') goto bad;
        ungetc(c, f);
        if (fscanf(f, "%d", &v[n++]) != 1) goto bad;
    }
    fgetc(f);                                           /* the one whitespace before the pixels */
    if (v[0] < 1 || v[1] < 1 || v[0] > 16384 || v[1] > 16384 || v[2] != 255) goto bad;
    size_t np = (size_t)v[0] * v[1];
    if (!(px = malloc(np * 3)) || fread(px, 3, np, f) != np) goto bad;
    fclose(f);
    *w = v[0], *h = v[1];
    return px;
bad:
    fprintf(stderr, "%s: not a binary 8-bit PPM (P6)\n", path);
    free(px);
    fclose(f);
    return NULL;
}

/* the frame that looks most like the picture (both brightness patterns, means removed), so the text
 * starts where the picture is. Samples every third cell of every third row. */
static int best_frame(const uint8_t *frames, size_t fsz, int NF, const unsigned char *px, int pw, int ph)
{
    int gw = SC * CW, gh = SR * CHh, n = 0;
    double s = fmax((double)gw / pw, (double)gh / ph), ox = (gw - pw * s) / 2, oy = (gh - ph * s) / 2;
    int cap = (SC / 3 + 1) * (SR / 3 + 1);
    float *want = malloc(cap * sizeof *want);
    int *at = malloc(cap * sizeof *at);
    if (!want || !at) { free(want); free(at); return 0; }
    double mean = 0;
    for (int r = 1; r < SR; r += 3)
        for (int c = 1; c < SC; c += 3) {
            double l = 0;                               /* the picture under this cell: 4 points */
            for (int k = 0; k < 4; k++) {
                int x = (int)((c * CW + CW * (0.25 + 0.5 * (k & 1)) - ox) / s);
                int y = (int)((r * CHh + CHh * (0.25 + 0.5 * (k >> 1)) - oy) / s);
                x = x < 0 ? 0 : x >= pw ? pw - 1 : x, y = y < 0 ? 0 : y >= ph ? ph - 1 : y;
                const unsigned char *q = px + ((size_t)y * pw + x) * 3;
                l += 0.2126 * q[0] + 0.7152 * q[1] + 0.0722 * q[2];
            }
            want[n] = l / 4, at[n] = (r * SC + c) * 4, mean += want[n++];
        }
    mean /= n;
    int best = 0;
    double bestd = INFINITY;
    for (int f = 0; f < NF; f++) {
        const uint8_t *fr = frames + fsz * f;
        double m = 0, d = 0;
        for (int i = 0; i < n; i++) m += 0.2126 * fr[at[i]] + 0.7152 * fr[at[i] + 1] + 0.0722 * fr[at[i] + 2];
        m /= n;
        for (int i = 0; i < n; i++)
            d += fabs(0.2126 * fr[at[i]] + 0.7152 * fr[at[i] + 1] + 0.0722 * fr[at[i] + 2] - m - (want[i] - mean));
        if (d < bestd) bestd = d, best = f;
    }
    free(want);
    free(at);
    return best;
}

/* A backend makes the surfaces and a current GL context, and presents the frames. */
struct backend {
    int (*open)(void);                                  /* 0 = ok */
    void (*before_poll)(void);                          /* handle queued events */
    void (*after_poll)(short revents);                  /* read what arrived on fd */
    void (*draw)(void);                                 /* draw the current frame everywhere */
    int fd;                                             /* poll this, set by open */
};
static struct backend be;
static unsigned long opt_wid;                           /* --wid: draw into this X window */
static int opt_tiles = 1;

/* ================================ X11 ================================ */
#ifdef HAVE_X11
static Display *dpy;
static Window xroot, xparent, xwin;
static int xown, XW, XH, rr_event = -1, layout = 1;   /* layout: window or monitors changed */
struct view { int x, y, w, h; };
static struct view views[MAXV];
static int nviews;

static int xerr(Display *d, XErrorEvent *e) { (void)d; (void)e; stop = 1; return 0; }   /* window gone */
static int xioerr(Display *d) { (void)d; _exit(0); }

/* one view per monitor (or per tile with --wid) */
static void find_views(void)
{
    nviews = 0;
    if (xown) {
        int n = 0;
        XRRMonitorInfo *m = XRRGetMonitors(dpy, xroot, True, &n);
        for (int i = 0; m && i < n && nviews < MAXV; i++)
            views[nviews++] = (struct view){ m[i].x, m[i].y, m[i].width, m[i].height };
        if (m) XRRFreeMonitors(m);
        if (!nviews) views[nviews++] = (struct view){ 0, 0, XW, XH };
    } else {
        for (int i = 0; i < opt_tiles; i++) views[nviews++] = (struct view){ i * (XW / opt_tiles), 0, XW / opt_tiles, XH };
    }
}

static int x11_open(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "asciiwall: can't open display\n"); return 1; }
    XSetErrorHandler(xerr);
    XSetIOErrorHandler(xioerr);
    xroot = DefaultRootWindow(dpy);
    xown = !opt_wid;
    xparent = xown ? xroot : (Window)opt_wid;
    XWindowAttributes pa;
    if (!XGetWindowAttributes(dpy, xparent, &pa)) { fprintf(stderr, "asciiwall: bad window\n"); return 1; }
    XW = pa.width, XH = pa.height;
    int att[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
    XVisualInfo *vi = glXChooseVisual(dpy, DefaultScreen(dpy), att);
    if (!vi) { fprintf(stderr, "asciiwall: no GL visual\n"); return 1; }
    XSetWindowAttributes swa = {
        .colormap = XCreateColormap(dpy, xparent, vi->visual, AllocNone),
        .event_mask = ExposureMask, .background_pixel = 0, .border_pixel = 0,
        .override_redirect = xown,                        /* window managers leave it alone */
    };
    xwin = XCreateWindow(dpy, xparent, 0, 0, XW, XH, 0, vi->depth, InputOutput, vi->visual,
                         CWColormap | CWEventMask | CWBackPixel | CWBorderPixel | CWOverrideRedirect, &swa);
    XSelectInput(dpy, xparent, StructureNotifyMask);
    if (xown) {
        Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);    /* compositors: no shadow */
        XChangeProperty(dpy, xwin, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)&type, 1);
        XStoreName(dpy, xwin, "asciiwall");
        XShapeCombineRectangles(dpy, xwin, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);   /* click-through */
        XLowerWindow(dpy, xwin);
        int rr_error;
        if (XRRQueryExtension(dpy, &rr_event, &rr_error))
            XRRSelectInput(dpy, xroot, RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask);
        else rr_event = -1;
    }
    XMapWindow(dpy, xwin);
    GLXContext glc = glXCreateContext(dpy, vi, NULL, True);
    if (!glc || !glXMakeCurrent(dpy, xwin, glc)) { fprintf(stderr, "asciiwall: no GL context\n"); return 1; }
    be.fd = ConnectionNumber(dpy);
    return 0;
}

static void x11_before_poll(void)
{
    while (XPending(dpy)) {
        XEvent e;
        XNextEvent(dpy, &e);
        if (e.type == Expose) dirty = 1;
        else if (e.type == ConfigureNotify && e.xconfigure.window == xparent &&
                 (e.xconfigure.width != XW || e.xconfigure.height != XH)) {
            XW = e.xconfigure.width, XH = e.xconfigure.height;
            XResizeWindow(dpy, xwin, XW, XH);
            layout = dirty = 1;
        } else if (rr_event >= 0 && (e.type == rr_event + RRScreenChangeNotify || e.type == rr_event + RRNotify)) {
            XRRUpdateConfiguration(&e);
            layout = dirty = 1;
        } else if (e.type == DestroyNotify && e.xdestroywindow.window == xparent) stop = 1;
    }
}

static void x11_after_poll(short revents) { (void)revents; }   /* XPending reads them next time round */

static void x11_draw(void)
{
    if (layout) { find_views(); layout = 0; }
    glClear(GL_COLOR_BUFFER_BIT);
    for (int i = 0; i < nviews; i++) draw_view(XH, views[i].x, views[i].y, views[i].w, views[i].h);
    if (snap) { snap = 0; save_ppm(XW, XH); }
    glXSwapBuffers(dpy, xwin);
}
#endif

/* ============================== Wayland ============================== */
#ifdef HAVE_WAYLAND
struct wout {                                           /* one output and the wallpaper surface on it */
    struct wl_output *out;
    uint32_t name;
    int oscale, pscale, scale;                          /* output's scale, surface's preferred, in use */
    struct wl_surface *surf;
    struct zwlr_layer_surface_v1 *ls;
    struct wl_egl_window *ew;
    EGLSurface es;
    struct wl_callback *cb;
    int w, h;                                           /* surface size, logical pixels */
    int busy, stale;                                    /* waiting for a frame callback; missed a frame */
    struct wout *next;
};
static struct wl_display *wd;
static struct wl_compositor *wcomp;
static uint32_t wcomp_ver;
static struct zwlr_layer_shell_v1 *wshell;
static struct wout *wouts;
static int wl_prepared;
static EGLDisplay egl_dpy;
static EGLConfig egl_cfg;
static EGLContext egl_ctx = EGL_NO_CONTEXT;

static void wout_resize(struct wout *o)                 /* (re)size the EGL window to size x scale */
{
    if (!o->surf || !o->w || !o->h) return;
    int s = o->pscale > 0 ? o->pscale : o->oscale > 0 ? o->oscale : 1;
    if (o->ew) wl_egl_window_resize(o->ew, o->w * s, o->h * s, 0, 0);
    else {
        o->ew = wl_egl_window_create(o->surf, o->w * s, o->h * s);
        o->es = o->ew ? eglCreatePlatformWindowSurface(egl_dpy, egl_cfg, o->ew, NULL) : EGL_NO_SURFACE;
        if (o->es == EGL_NO_SURFACE) { fprintf(stderr, "asciiwall: can't make an EGL surface\n"); stop = 1; return; }
        eglMakeCurrent(egl_dpy, o->es, o->es, egl_ctx);
        eglSwapInterval(egl_dpy, 0);                    /* frame callbacks pace us: never block in swap */
    }
    o->scale = s;
    wl_surface_set_buffer_scale(o->surf, s);
    o->stale = dirty = 1;
}

static void wout_drop(struct wout *o)                   /* destroy the surface, keep the output */
{
    if (o->cb) wl_callback_destroy(o->cb);
    if (o->es != EGL_NO_SURFACE) {
        eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx);
        eglDestroySurface(egl_dpy, o->es);
    }
    if (o->ew) wl_egl_window_destroy(o->ew);
    if (o->ls) zwlr_layer_surface_v1_destroy(o->ls);
    if (o->surf) wl_surface_destroy(o->surf);
    o->cb = NULL, o->es = EGL_NO_SURFACE, o->ew = NULL, o->ls = NULL, o->surf = NULL;
    o->w = o->h = o->busy = o->stale = 0;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
    (void)t;
    struct wout *o = data;
    wl_callback_destroy(cb);
    if (o->cb == cb) o->cb = NULL;
    o->busy = 0;
    if (o->stale) dirty = 1;
}
static const struct wl_callback_listener frame_listener = { frame_done };

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
    struct wout *o = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if ((int)w != o->w || (int)h != o->h || !o->ew) { o->w = w, o->h = h; wout_resize(o); }
    o->stale = dirty = 1;                               /* commit a frame for this configure */
}
static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) { (void)ls; wout_drop(data); dirty = 1; }
static const struct zwlr_layer_surface_v1_listener ls_listener = { ls_configure, ls_closed };

static void s_enter(void *d, struct wl_surface *s, struct wl_output *o) { (void)d; (void)s; (void)o; }
static void s_leave(void *d, struct wl_surface *s, struct wl_output *o) { (void)d; (void)s; (void)o; }
static void s_scale(void *data, struct wl_surface *s, int32_t f)
{
    (void)s;
    struct wout *o = data;
    if (f != o->pscale) { o->pscale = f; wout_resize(o); }
}
static void s_transform(void *d, struct wl_surface *s, uint32_t t) { (void)d; (void)s; (void)t; }
static const struct wl_surface_listener surf_listener = { s_enter, s_leave, s_scale, s_transform };

static void o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                       int32_t sp, const char *make, const char *model, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)make; (void)model; (void)tr; }
static void o_mode(void *d, struct wl_output *o, uint32_t fl, int32_t w, int32_t h, int32_t r)
{ (void)d; (void)o; (void)fl; (void)w; (void)h; (void)r; }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *data, struct wl_output *out, int32_t f)
{
    (void)out;
    struct wout *o = data;
    o->oscale = f;
    if (!o->pscale) wout_resize(o);                     /* compositor doesn't tell the surface itself */
}
static const struct wl_output_listener out_listener = { o_geometry, o_mode, o_done, o_scale, NULL, NULL };

static void wout_surface(struct wout *o)                /* the wallpaper surface for one output */
{
    if (o->surf || !wcomp || !wshell) return;
    o->surf = wl_compositor_create_surface(wcomp);
    if (wcomp_ver >= 6) wl_surface_add_listener(o->surf, &surf_listener, o);
    struct wl_region *none = wl_compositor_create_region(wcomp);
    wl_surface_set_input_region(o->surf, none);         /* click-through */
    wl_region_destroy(none);
    o->ls = zwlr_layer_shell_v1_get_layer_surface(wshell, o->surf, o->out, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
                                                   "wallpaper");
    zwlr_layer_surface_v1_set_size(o->ls, 0, 0);        /* the whole output */
    zwlr_layer_surface_v1_set_anchor(o->ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->ls, -1);   /* under the bar too */
    zwlr_layer_surface_v1_add_listener(o->ls, &ls_listener, o);
    wl_surface_commit(o->surf);                         /* the compositor answers with a configure */
}

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    (void)data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        wcomp_ver = ver < 6 ? ver : 6;
        wcomp = wl_registry_bind(r, name, &wl_compositor_interface, wcomp_ver);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        wshell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (!strcmp(iface, wl_output_interface.name)) {
        struct wout *o = calloc(1, sizeof *o);
        if (!o) return;
        o->name = name, o->oscale = 1, o->es = EGL_NO_SURFACE;
        o->out = wl_registry_bind(r, name, &wl_output_interface, ver < 2 ? ver : 2);
        wl_output_add_listener(o->out, &out_listener, o);
        o->next = wouts, wouts = o;
        if (egl_ctx != EGL_NO_CONTEXT) wout_surface(o);  /* a monitor plugged in later */
    }
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name)
{
    (void)data; (void)r;
    for (struct wout **p = &wouts; *p; p = &(*p)->next)
        if ((*p)->name == name) {
            struct wout *o = *p;
            *p = o->next;
            wout_drop(o);
            wl_output_destroy(o->out);
            free(o);
            return;
        }
}
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static int wl_open(void)
{
    if (!(wd = wl_display_connect(NULL))) { fprintf(stderr, "asciiwall: can't connect to Wayland\n"); return 1; }
    wl_registry_add_listener(wl_display_get_registry(wd), &reg_listener, NULL);
    wl_display_roundtrip(wd);                           /* globals */
    wl_display_roundtrip(wd);                           /* output scales */
    if (!wcomp || !wshell) {
        fprintf(stderr, "asciiwall: this compositor has no wlr-layer-shell, so no wallpaper surfaces\n");
        return 1;
    }
    egl_dpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wd, NULL);
    if (egl_dpy == EGL_NO_DISPLAY || !eglInitialize(egl_dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API)) {
        fprintf(stderr, "asciiwall: no EGL with desktop OpenGL\n");
        return 1;
    }
    EGLint att[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                     EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cfgs[64];
    EGLint n = 0;
    if (!eglChooseConfig(egl_dpy, att, cfgs, 64, &n) || n < 1) { fprintf(stderr, "asciiwall: no EGL config\n"); return 1; }
    egl_cfg = cfgs[0];
    for (int i = 0; i < n; i++) {                       /* prefer no alpha: an opaque wallpaper */
        EGLint a = 1;
        if (eglGetConfigAttrib(egl_dpy, cfgs[i], EGL_ALPHA_SIZE, &a) && a == 0) { egl_cfg = cfgs[i]; break; }
    }
    egl_ctx = eglCreateContext(egl_dpy, egl_cfg, EGL_NO_CONTEXT, NULL);
    if (egl_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx)) {
        fprintf(stderr, "asciiwall: no GL context\n");
        return 1;
    }
    for (struct wout *o = wouts; o; o = o->next) wout_surface(o);
    wl_display_flush(wd);
    be.fd = wl_display_get_fd(wd);
    return 0;
}

static void wl_before_poll(void)
{
    while (wl_display_prepare_read(wd) != 0)
        if (wl_display_dispatch_pending(wd) < 0) { stop = 1; return; }
    wl_prepared = 1;
    wl_display_flush(wd);
}

static void wl_after_poll(short revents)
{
    if (wl_prepared) {
        wl_prepared = 0;
        if (revents & POLLIN) { if (wl_display_read_events(wd) < 0) { stop = 1; return; } }
        else wl_display_cancel_read(wd);
    }
    if (revents & (POLLERR | POLLHUP)) stop = 1;        /* compositor gone */
    if (wl_display_dispatch_pending(wd) < 0) stop = 1;
}

static void wl_draw(void)
{
    int snapped = 0;
    for (struct wout *o = wouts; o; o = o->next) {
        if (o->es == EGL_NO_SURFACE) continue;
        int want_snap = snap && !snapped;
        if (o->busy && !want_snap) { o->stale = 1; continue; }   /* hidden, or the last frame is still up */
        int bw = o->w * o->scale, bh = o->h * o->scale;
        if (!eglMakeCurrent(egl_dpy, o->es, o->es, egl_ctx)) continue;
        draw_view(bh, 0, 0, bw, bh);
        if (want_snap) { save_ppm(bw, bh); snapped = 1; }
        if (!o->busy) {
            o->cb = wl_surface_frame(o->surf);
            wl_callback_add_listener(o->cb, &frame_listener, o);
            o->busy = 1;
        }
        o->stale = 0;
        eglSwapBuffers(egl_dpy, o->es);                 /* attaches, damages and commits */
    }
    snap = 0;                                           /* no surface yet: nothing to save */
}
#endif

static const char USAGE[] =
    "usage: asciiwall FILE.asc [options]\n"
    "  --fps N      redraw at most N times a second (default: the animation's own rate)\n"
    "  --bg K       dim colour behind the characters, 0..1 (default 0.3, 0 = black)\n"
    "  --sock PATH  open a control socket (pause, speed, video-zoom, brightness)\n"
    "  --wid ID     X11: draw inside this window instead of making a desktop window\n"
    "  --tiles N    with --wid: repeat the picture N times side by side\n"
    "  --still PPM  start on this picture and burn it into the text; kill -USR2 burns the text back\n"
    "               into it and exits (give it the picture your wallpaper program shows underneath)\n"
    "  --origin X,Y where the fire starts, as fractions of the screen (default 0.5,0.5)\n"
    "  --transition S  seconds the fire takes to cross the screen (default 1.8)\n"
    "  --vivid S    colour saturation, 1 = as converted (default 1)\n"
    "  --gain G     brightness of the text, 1 = as converted (default 1)\n"
    "  --smooth     blend colours between characters instead of one flat colour per cell\n"
    "  --curve C    contrast: above 1 makes bright parts brighter and dark parts darker (default 1)\n"
    "  --start N    first frame (default: with --still, the frame most like the picture; else 0)\n"
    "Draws on Wayland when WAYLAND_DISPLAY is set (and no --wid), otherwise on X11.\n";

static uint16_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }

int main(int argc, char **argv)
{
    const char *file = NULL, *sock = NULL, *still_path = NULL;
    double ofps = 0, bgk = 0.3, tdur = 1.8, sx = 0.5, sy = 0.5, vivid = 1, gain = 1, curve = 1;
    int start = -1, smoothc = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--tiles") && i + 1 < argc) opt_tiles = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock = argv[++i];
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) ofps = atof(argv[++i]);
        else if (!strcmp(argv[i], "--bg") && i + 1 < argc) bgk = atof(argv[++i]);
        else if (!strcmp(argv[i], "--wid") && i + 1 < argc) opt_wid = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--still") && i + 1 < argc) still_path = argv[++i];
        else if (!strcmp(argv[i], "--vivid") && i + 1 < argc) vivid = atof(argv[++i]);
        else if (!strcmp(argv[i], "--gain") && i + 1 < argc) gain = atof(argv[++i]);
        else if (!strcmp(argv[i], "--curve") && i + 1 < argc) curve = atof(argv[++i]);
        else if (!strcmp(argv[i], "--smooth")) smoothc = 1;
        else if (!strcmp(argv[i], "--transition") && i + 1 < argc) tdur = atof(argv[++i]);
        else if (!strcmp(argv[i], "--start") && i + 1 < argc) start = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--origin") && i + 1 < argc) {
            if (sscanf(argv[++i], "%lf,%lf", &sx, &sy) != 2) { fputs(USAGE, stderr); return 2; }
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { fputs(USAGE, stdout); return 0; }
        else if (argv[i][0] == '-' || file) { fputs(USAGE, stderr); return 2; }
        else file = argv[i];
    }
    if (!file || opt_tiles < 1 || opt_tiles > MAXV || ofps < 0 || !(tdur > 0)) { fputs(USAGE, stderr); return 2; }
    sx = fmin(fmax(sx, 0), 1), sy = fmin(fmax(sy, 0), 1);

    /* ---- where to draw ---- */
#ifdef HAVE_WAYLAND
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (!opt_wid && wl && *wl)
        be = (struct backend){ wl_open, wl_before_poll, wl_after_poll, wl_draw, -1 };
#endif
#ifdef HAVE_X11
    if (!be.open) be = (struct backend){ x11_open, x11_before_poll, x11_after_poll, x11_draw, -1 };
#endif
    if (!be.open) {
        fprintf(stderr, "asciiwall: this build draws on Wayland only, and %s\n",
                opt_wid ? "--wid needs X11" : "WAYLAND_DISPLAY is not set");
        return 1;
    }

    /* ---- the .asc file ---- */
    int fd = open(file, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || st.st_size < 20) { perror(file); return 1; }
    const uint8_t *map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || memcmp(map, "ASCW", 4) || u16(map + 4) != 3) {
        fprintf(stderr, "%s: not a v3 .asc file (build one with asciigrid)\n", file);
        return 1;
    }
    SC = u16(map + 6), SR = u16(map + 8);
    int NF = u16(map + 10), FPS = u16(map + 12);
    CW = u16(map + 14), CHh = u16(map + 16);
    int NG = u16(map + 18);
    const uint8_t *fgk = map + 20, *atlas = fgk + NG, *frames = atlas + (size_t)NG * CW * CHh;
    size_t fsz = (size_t)SC * SR * 4;
    if (!SC || !SR || !NF || !FPS || !CW || !CHh || !NG || NG > 256 ||
        (off_t)(frames - map) + (off_t)fsz * NF > st.st_size) {
        fprintf(stderr, "%s: truncated or damaged\n", file);
        return 1;
    }
    /* ---- the picture underneath, and the frame that matches it ---- */
    int pw = 0, ph = 0;
    unsigned char *still = still_path ? load_ppm(still_path, &pw, &ph) : NULL;
    if (start < 0) start = still ? best_frame(frames, fsz, NF, still, pw, ph) : 0;
    start %= NF;
    madvise((void *)map, st.st_size, MADV_SEQUENTIAL);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_stop };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    struct sigaction su = { .sa_handler = on_snap };
    sigaction(SIGUSR1, &su, NULL);
    struct sigaction sl = { .sa_handler = on_leave };
    sigaction(SIGUSR2, &sl, NULL);

    /* ---- IPC socket ---- */
    if (sock) {
        unlink(sock);
        lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof a.sun_path, "%s", sock);
        if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(lfd, 4) < 0) {
            perror(sock);
            if (lfd >= 0) close(lfd);
            lfd = -1;
        } else {
            struct stat ss;
            if (stat(sock, &ss) == 0) sock_ino = ss.st_ino;
        }
    }

    /* ---- surfaces + GL ---- */
    if (be.open()) return 1;

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, VS));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER, FS));
    glLinkProgram(prog);
    GLint linked;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) { fprintf(stderr, "asciiwall: shader link failed\n"); return 1; }
    glUseProgram(prog);
    GLuint vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);

    GLuint tex[3];
    glGenTextures(3, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (still) {
        glActiveTexture(GL_TEXTURE2);                     /* the picture underneath */
        glBindTexture(GL_TEXTURE_2D, tex[2]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, pw, ph, 0, GL_RGB, GL_UNSIGNED_BYTE, still);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        free(still);
    }
    glActiveTexture(GL_TEXTURE1);                         /* glyph atlas */
    glBindTexture(GL_TEXTURE_2D, tex[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, NG * CW, CHh, 0, GL_RED, GL_UNSIGNED_BYTE, atlas);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE0);                         /* cells, replaced every frame */
    glBindTexture(GL_TEXTURE_2D, tex[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SC, SR, 0, GL_RGBA, GL_UNSIGNED_BYTE, frames + fsz * start);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glUniform1i(glGetUniformLocation(prog, "cells"), 0);
    glUniform1i(glGetUniformLocation(prog, "atlas"), 1);
    float k[256];
    for (int i = 0; i < NG; i++) k[i] = fgk[i] / 255.0f;
    glUniform1fv(glGetUniformLocation(prog, "fgk"), NG, k);
    glUniform2i(glGetUniformLocation(prog, "grid"), SC, SR);
    glUniform2i(glGetUniformLocation(prog, "cell"), CW, CHh);
    glUniform1f(glGetUniformLocation(prog, "bgk"), bgk);
    glUniform1f(glGetUniformLocation(prog, "vivid"), vivid);
    glUniform1f(glGetUniformLocation(prog, "gain"), gain);
    glUniform1i(glGetUniformLocation(prog, "smoothc"), smoothc);
    glUniform1f(glGetUniformLocation(prog, "curve"), curve > 0 ? curve : 1);
    u_origin = glGetUniformLocation(prog, "origin"), u_winh = glGetUniformLocation(prog, "winh");
    u_view = glGetUniformLocation(prog, "view");
    GLint u_zoom = glGetUniformLocation(prog, "zoomf"),
          u_fk = glGetUniformLocation(prog, "flashk"), u_fa = glGetUniformLocation(prog, "flasha");
    glUniform1i(glGetUniformLocation(prog, "still"), 2);
    glUniform1i(glGetUniformLocation(prog, "ng"), NG);
    glUniform2f(glGetUniformLocation(prog, "stillsz"), pw, ph);
    glUniform2f(glGetUniformLocation(prog, "spark"), sx, sy);
    GLint u_mode = glGetUniformLocation(prog, "mode"), u_prog = glGetUniformLocation(prog, "prog"),
          u_ttime = glGetUniformLocation(prog, "ttime"), u_ign = glGetUniformLocation(prog, "ign");

    if (ofps == 0 || ofps > FPS) ofps = FPS;
    double pos = start, next = now(), tick = 1.0 / ofps, step = FPS / ofps;
    int shown = start;                                    /* frame in the texture */
    double drawn_zoom = NAN, drawn_bright = NAN;

    /* the fire: mode 1 = picture -> text (at the start), 2 = text -> picture (after USR2), 0 = just text.
     * tp runs 0..1 (backwards if told to leave halfway through mode 1); its clock starts at the first frame
     * that reaches the screen, so the whole thing is seen. */
    int mode = pw ? 1 : 0, tdir = 1;
    double tp = 0, tlast = 0, tclock = 0, tnext = 0;
    glUniform1i(u_mode, mode);

    while (!stop) {
        if (leave) {
            leave = 0;
            if (!pw) break;                                 /* no picture to burn into: just go */
            if (mode == 0) mode = 2, tp = 0, tdir = 1, tlast = 0, tclock = 0, dirty = 1;
            else if (mode == 1) tdir = -1;                  /* halfway in: the fire draws back */
            glUniform1i(u_mode, mode);
        }
        be.before_poll();
        if (stop) break;

        /* wait for the next tick (or forever while paused), serving IPC and the display meanwhile */
        struct pollfd fds[MAXC + 2];
        int n = 0;
        fds[n++] = (struct pollfd){ .fd = be.fd, .events = POLLIN };
        int ipc0 = n;
        if (lfd >= 0) fds[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        int cl0 = n;
        for (int i = 0; i < ncl; i++) fds[n++] = (struct pollfd){ .fd = cfd[i], .events = POLLIN };
        double wait = dirty ? 0 : paused ? 1.0 : next - now();
        if (mode && tnext - now() < wait) wait = tnext - now();   /* the fire redraws at 60 fps */
        int pr = poll(fds, n, wait > 0 ? (int)(wait * 1000) + 1 : 0);
        be.after_poll(pr > 0 ? fds[0].revents : 0);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            if (lfd >= 0 && fds[ipc0].revents & POLLIN) {
                int c = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (c >= 0) { if (ncl < MAXC) cfd[ncl++] = c; else close(c); }
            }
            for (int i = ncl - 1; i >= 0; i--)
                if (cl0 + i < n && fds[cl0 + i].revents) ipc_read(i);
        }
        if (stop) break;

        double t = now();
        if (!paused && t >= next) {
            next += tick;
            if (next < t - 1) next = t + tick;           /* fell far behind (suspend?): resync */
            pos = fmod(pos + speed * step, NF);
            if ((int)pos != shown) {
                shown = (int)pos;
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SC, SR, GL_RGBA, GL_UNSIGNED_BYTE, frames + fsz * shown);
                dirty = 1;
            }
        } else if (paused) next = t;
        if (mode) {
            if (drew) {                                     /* its clock runs once frames reach the screen */
                if (tlast > 0) { double dt = fmin(t - tlast, 0.1); tp += tdir * dt / tdur, tclock += dt; }
                tlast = t;
            }
            if (t >= tnext) dirty = 1, tnext = t + 1.0 / 60;
            if (mode == 1 && tp >= 1) { mode = 0; glUniform1i(u_mode, 0); dirty = 1; }
            else if (tdir < 0 && tp <= 0) break;            /* the fire drew back: only the picture is left */
            else if (mode == 2 && tp >= 1) break;           /* burnt into the picture, which is underneath us */
        }
        if (zoom != drawn_zoom || bright != drawn_bright || snap) dirty = 1;
        if (!dirty) continue;

        if (mode) {
            double c = fmin(fmax(tp, 0), 1), e = c < 0.5 ? 2 * c * c : 1 - 2 * (1 - c) * (1 - c);
            glUniform1f(u_prog, e);                         /* catches, races, then dies down */
            glUniform1f(u_ttime, tclock);
            double ig = tdir > 0 ? tclock / 0.25 : c / 0.06;   /* flares up as it catches, dies as it draws back */
            ig = fmin(fmax(ig, 0), 1);
            glUniform1f(u_ign, ig * ig * (3 - 2 * ig));
        }
        glUniform1f(u_zoom, pow(2, -zoom));
        double l = fmax(0, bright) / 100;                 /* mpv brightness is -100..100 */
        glUniform1f(u_fk, 1 + 2 * l);
        glUniform1f(u_fa, l);
        drawn_zoom = zoom, drawn_bright = bright;
        dirty = 0;                                        /* before drawing: frame callbacks may set it again */
        be.draw();
    }

    struct stat ss;
    if (sock && lfd >= 0 && stat(sock, &ss) == 0 && ss.st_ino == sock_ino) unlink(sock);
    return 0;
}
