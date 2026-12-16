/* asciiwall - live ASCII wallpaper for X11. Draws a precomputed .asc animation (characters + colours
 * per cell, glyph bitmaps included) as text, on the GPU: each frame uploads one small cell texture and
 * a fragment shader draws every glyph. Build .asc files from any video with asciigrid.py.
 *
 * Makes its own click-through window at the bottom of the stack and shows the animation centred on
 * every monitor. With --wid it draws inside an existing window instead (xwinwrap, xscreensaver, ...).
 *
 * --sock opens a control socket that understands a little of mpv's JSON IPC:
 *   pause, speed, video-zoom, brightness. Anything else is answered with an error and ignored.
 *
 * kill -USR1 saves the next drawn frame to $XDG_RUNTIME_DIR/asciiwall.ppm
 */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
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

static volatile sig_atomic_t stop, snap;
static void on_stop(int s) { (void)s; stop = 1; }
static void on_snap(int s) { (void)s; snap = 1; }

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
    "uniform float fgk[256];    // foreground brightness per glyph\n"
    "uniform ivec2 grid, cell, origin;\n"
    "uniform int winh;\n"
    "uniform float zoomf, bgk, flashk, flasha;\n"
    "out vec4 frag;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    p.y = winh - 1 - p.y;\n"
    "    ivec2 q = p - origin;\n"
    "    if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, grid * cell))) { frag = vec4(0, 0, 0, 1); return; }\n"
    "    ivec2 c = q / cell, g = q - c * cell;\n"
    "    vec2 cc = (vec2(c) + 0.5 - vec2(grid) * 0.5) * zoomf + vec2(grid) * 0.5;\n"
    "    vec4 d = texelFetch(cells, clamp(ivec2(floor(cc)), ivec2(0), grid - 1), 0);\n"
    "    int gi = int(d.a * 255.0 + 0.5);\n"
    "    float ink = texelFetch(atlas, ivec2(gi * cell.x + g.x, g.y), 0).r;\n"
    "    float m = max(max(d.r, d.g), d.b);\n"
    "    vec3 fg = d.rgb / max(m, 0.001) * fgk[gi];\n"
    "    vec3 col = mix(d.rgb * bgk, fg, ink);\n"
    "    frag = vec4(min(col * flashk + flasha, 1.0), 1.0);\n"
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

static int xerr(Display *d, XErrorEvent *e) { (void)d; (void)e; stop = 1; return 0; }   /* window gone */
static int xioerr(Display *d) { (void)d; _exit(0); }

/* ---- where to draw: one view per monitor (or per tile with --wid) ---- */
struct view { int x, y, w, h; };
static struct view views[MAXV];
static int nviews;

static void find_views(Display *dpy, Window root, int own, int tiles, int W, int H)
{
    nviews = 0;
    if (own) {
        int n = 0;
        XRRMonitorInfo *m = XRRGetMonitors(dpy, root, True, &n);
        for (int i = 0; m && i < n && nviews < MAXV; i++)
            views[nviews++] = (struct view){ m[i].x, m[i].y, m[i].width, m[i].height };
        if (m) XRRFreeMonitors(m);
        if (!nviews) views[nviews++] = (struct view){ 0, 0, W, H };
    } else {
        for (int i = 0; i < tiles; i++) views[nviews++] = (struct view){ i * (W / tiles), 0, W / tiles, H };
    }
}

static const char USAGE[] =
    "usage: asciiwall FILE.asc [options]\n"
    "  --fps N      redraw at most N times a second (default: the animation's own rate)\n"
    "  --bg K       dim colour behind the characters, 0..1 (default 0.3, 0 = black)\n"
    "  --sock PATH  open a control socket (pause, speed, video-zoom, brightness)\n"
    "  --wid ID     draw inside this window instead of making a desktop window\n"
    "  --tiles N    with --wid: repeat the picture N times side by side\n";

static uint16_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }

int main(int argc, char **argv)
{
    const char *file = NULL, *sock = NULL;
    Window parent = 0;
    int tiles = 1, own = 1;                               /* own desktop window, or a guest in --wid */
    double ofps = 0, bgk = 0.3;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--tiles") && i + 1 < argc) tiles = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock = argv[++i];
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) ofps = atof(argv[++i]);
        else if (!strcmp(argv[i], "--bg") && i + 1 < argc) bgk = atof(argv[++i]);
        else if (!strcmp(argv[i], "--wid") && i + 1 < argc) { own = 0; parent = strtoul(argv[++i], NULL, 0); }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { fputs(USAGE, stdout); return 0; }
        else if (argv[i][0] == '-' || file) { fputs(USAGE, stderr); return 2; }
        else file = argv[i];
    }
    if (!file || (!own && !parent) || tiles < 1 || tiles > MAXV || ofps < 0) { fputs(USAGE, stderr); return 2; }

    /* ---- the .asc file ---- */
    int fd = open(file, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || st.st_size < 20) { perror(file); return 1; }
    const uint8_t *map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || memcmp(map, "ASCW", 4) || u16(map + 4) != 3) {
        fprintf(stderr, "%s: not a v3 .asc file (build one with asciigrid)\n", file);
        return 1;
    }
    int SC = u16(map + 6), SR = u16(map + 8), NF = u16(map + 10), FPS = u16(map + 12);
    int CW = u16(map + 14), CHh = u16(map + 16), NG = u16(map + 18);
    const uint8_t *fgk = map + 20, *atlas = fgk + NG, *frames = atlas + (size_t)NG * CW * CHh;
    size_t fsz = (size_t)SC * SR * 4;
    if (!SC || !SR || !NF || !FPS || !CW || !CHh || !NG || NG > 256 ||
        (off_t)(frames - map) + (off_t)fsz * NF > st.st_size) {
        fprintf(stderr, "%s: truncated or damaged\n", file);
        return 1;
    }
    madvise((void *)map, st.st_size, MADV_SEQUENTIAL);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_stop };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    struct sigaction su = { .sa_handler = on_snap };
    sigaction(SIGUSR1, &su, NULL);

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

    /* ---- window + GL ---- */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "asciiwall: can't open display\n"); return 1; }
    XSetErrorHandler(xerr);
    XSetIOErrorHandler(xioerr);
    Window root = DefaultRootWindow(dpy);
    if (own) parent = root;
    XWindowAttributes pa;
    if (!XGetWindowAttributes(dpy, parent, &pa)) { fprintf(stderr, "asciiwall: bad window\n"); return 1; }
    int W = pa.width, H = pa.height;
    int att[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
    XVisualInfo *vi = glXChooseVisual(dpy, DefaultScreen(dpy), att);
    if (!vi) { fprintf(stderr, "asciiwall: no GL visual\n"); return 1; }
    XSetWindowAttributes swa = {
        .colormap = XCreateColormap(dpy, parent, vi->visual, AllocNone),
        .event_mask = ExposureMask, .background_pixel = 0, .border_pixel = 0,
        .override_redirect = own,                         /* window managers leave it alone */
    };
    Window win = XCreateWindow(dpy, parent, 0, 0, W, H, 0, vi->depth, InputOutput, vi->visual,
                               CWColormap | CWEventMask | CWBackPixel | CWBorderPixel | CWOverrideRedirect, &swa);
    XSelectInput(dpy, parent, StructureNotifyMask);
    int rr_event = -1, rr_error;
    if (own) {
        Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);    /* compositors: no shadow */
        XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)&type, 1);
        XStoreName(dpy, win, "asciiwall");
        XShapeCombineRectangles(dpy, win, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);   /* click-through */
        XLowerWindow(dpy, win);
        if (XRRQueryExtension(dpy, &rr_event, &rr_error))
            XRRSelectInput(dpy, root, RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask);
        else rr_event = -1;
    }
    XMapWindow(dpy, win);
    GLXContext glc = glXCreateContext(dpy, vi, NULL, True);
    if (!glc || !glXMakeCurrent(dpy, win, glc)) { fprintf(stderr, "asciiwall: no GL context\n"); return 1; }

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

    GLuint tex[2];
    glGenTextures(2, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glActiveTexture(GL_TEXTURE1);                         /* glyph atlas */
    glBindTexture(GL_TEXTURE_2D, tex[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, NG * CW, CHh, 0, GL_RED, GL_UNSIGNED_BYTE, atlas);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE0);                         /* cells, replaced every frame */
    glBindTexture(GL_TEXTURE_2D, tex[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SC, SR, 0, GL_RGBA, GL_UNSIGNED_BYTE, frames);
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
    GLint u_origin = glGetUniformLocation(prog, "origin"), u_winh = glGetUniformLocation(prog, "winh"),
          u_zoom = glGetUniformLocation(prog, "zoomf"),
          u_fk = glGetUniformLocation(prog, "flashk"), u_fa = glGetUniformLocation(prog, "flasha");
    int layout = 1;                                       /* window or monitors changed: redo geometry */

    if (ofps == 0 || ofps > FPS) ofps = FPS;
    double pos = 0, next = now(), tick = 1.0 / ofps, step = FPS / ofps;
    int shown = 0, dirty = 1;                             /* frame in the texture; needs a redraw */
    double drawn_zoom = NAN, drawn_bright = NAN;

    while (!stop) {
        while (XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            if (e.type == Expose) dirty = 1;
            else if (e.type == ConfigureNotify && e.xconfigure.window == parent &&
                     (e.xconfigure.width != W || e.xconfigure.height != H)) {
                W = e.xconfigure.width, H = e.xconfigure.height;
                XResizeWindow(dpy, win, W, H);
                layout = dirty = 1;
            } else if (rr_event >= 0 && (e.type == rr_event + RRScreenChangeNotify || e.type == rr_event + RRNotify)) {
                XRRUpdateConfiguration(&e);
                layout = dirty = 1;
            } else if (e.type == DestroyNotify && e.xdestroywindow.window == parent) stop = 1;
        }
        if (stop) break;

        /* wait for the next tick (or forever while paused), serving IPC and X meanwhile */
        struct pollfd fds[MAXC + 2];
        int n = 0;
        fds[n++] = (struct pollfd){ .fd = ConnectionNumber(dpy), .events = POLLIN };
        int ipc0 = n;
        if (lfd >= 0) fds[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        int cl0 = n;
        for (int i = 0; i < ncl; i++) fds[n++] = (struct pollfd){ .fd = cfd[i], .events = POLLIN };
        double wait = dirty ? 0 : paused ? 1.0 : next - now();
        int pr = poll(fds, n, wait > 0 ? (int)(wait * 1000) + 1 : 0);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            if (lfd >= 0 && fds[ipc0].revents & POLLIN) {
                int c = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (c >= 0) { if (ncl < MAXC) cfd[ncl++] = c; else close(c); }
            }
            for (int i = ncl - 1; i >= 0; i--)
                if (cl0 + i < n && fds[cl0 + i].revents) ipc_read(i);
        }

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
        if (zoom != drawn_zoom || bright != drawn_bright || snap) dirty = 1;
        if (!dirty) continue;

        if (layout) {
            find_views(dpy, root, own, tiles, W, H);
            glUniform1i(u_winh, H);
            layout = 0;
        }
        glUniform1f(u_zoom, pow(2, -zoom));
        double l = fmax(0, bright) / 100;                 /* mpv brightness is -100..100 */
        glUniform1f(u_fk, 1 + 2 * l);
        glUniform1f(u_fa, l);
        drawn_zoom = zoom, drawn_bright = bright;
        glClear(GL_COLOR_BUFFER_BIT);
        for (int i = 0; i < nviews; i++) {
            struct view v = views[i];
            glViewport(v.x, H - v.y - v.h, v.w, v.h);
            glUniform2i(u_origin, v.x + (v.w - SC * CW) / 2, v.y + (v.h - SR * CHh) / 2);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        if (snap) { snap = 0; save_ppm(W, H); }
        glXSwapBuffers(dpy, win);
        dirty = 0;
    }

    struct stat ss;
    if (sock && lfd >= 0 && stat(sock, &ss) == 0 && ss.st_ino == sock_ino) unlink(sock);
    return 0;
}
