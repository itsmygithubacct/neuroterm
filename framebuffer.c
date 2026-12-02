/* Linux virtual console frontend. A PTY isolates the login session from the
 * physical VT. Only the process granted the active VT writes scanout. */
#define _GNU_SOURCE
#include "glyphs.h"
#include "neuroterm_terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

enum { CW = 8, CH = 16 };
struct display {
    int fd;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    uint8_t *map;
    uint32_t *canvas;
    int shown;
};

static void unmap_display(struct display *d)
{
    if (d->map) munmap(d->map, d->fix.smem_len);
    free(d->canvas);
    d->map = NULL;
    d->canvas = NULL;
}

static int channel(struct fb_bitfield f, unsigned offset)
{
    return f.length == 8 && f.offset == offset && !f.msb_right;
}

/* The virtio DRM framebuffer in the target guest uses packed XRGB8888. */
static int map_display(struct display *d)
{
    unmap_display(d);
    d->shown = 0;
    if (ioctl(d->fd, FBIOGET_FSCREENINFO, &d->fix) ||
        ioctl(d->fd, FBIOGET_VSCREENINFO, &d->var)) return -1;
    const struct fb_var_screeninfo *v = &d->var;
    uint64_t right = (uint64_t)v->xoffset + v->xres;
    uint64_t bottom = (uint64_t)v->yoffset + v->yres;
    if (d->fix.type != FB_TYPE_PACKED_PIXELS || d->fix.visual != FB_VISUAL_TRUECOLOR ||
        v->bits_per_pixel != 32 || v->nonstd || v->grayscale ||
        !channel(v->red, 16) || !channel(v->green, 8) || !channel(v->blue, 0) ||
        (v->transp.length && !channel(v->transp, 24)) ||
        v->xres < CW || v->yres < CH || v->xres > 8192 || v->yres > 8192 ||
        right > v->xres_virtual || bottom > v->yres_virtual ||
        right * 4 > d->fix.line_length ||
        (bottom - 1) * d->fix.line_length + right * 4 > d->fix.smem_len) {
        errno = ENOTSUP;
        return -1;
    }
    void *mem = mmap(NULL, d->fix.smem_len, PROT_WRITE, MAP_SHARED, d->fd, 0);
    if (mem == MAP_FAILED) return -1;
    d->map = mem;
    d->canvas = calloc((size_t)v->xres * v->yres, sizeof *d->canvas);
    return d->canvas ? 0 : -1;
}

static void fill(void *user, int x, int y, int w, int h, uint32_t rgb)
{
    struct display *d = user;
    for (int dy = 0; dy < h; ++dy) {
        uint32_t *row = d->canvas + (size_t)(y + dy) * d->var.xres + x;
        for (int dx = 0; dx < w; ++dx) row[dx] = 0xff000000u | rgb;
    }
}

static void glyph(void *user, uint32_t ch, unsigned style, int x, int y,
                  int w, int h, uint32_t rgb)
{
    struct display *d = user;
    const uint8_t *mask = glyphs_mask(ch, style, w == 2 * CW, CW, h);
    if (!mask) return;
    for (int dy = 0; dy < h; ++dy) {
        uint32_t *row = d->canvas + (size_t)(y + dy) * d->var.xres + x;
        for (int dx = 0; dx < w; ++dx) {
            unsigned a = *mask++;
            uint32_t pixel = 0xff000000u;
            for (unsigned shift = 0; shift <= 16; shift += 8) {
                unsigned fg = (rgb >> shift) & 255, bg = (row[dx] >> shift) & 255;
                pixel |= ((fg * a + bg * (255 - a) + 127) / 255) << shift;
            }
            row[dx] = pixel;
        }
    }
}

static void paint(struct display *d, neuroterm *t)
{
    neuroterm_painter painter = {d, fill, glyph};
    neuroterm_cell_style style = {.foreground = NEUROTERM_FG, .background = NEUROTERM_BG,
        .focused = true, .paint_default_background = true, .cursor_shape = t->cursor_shape};
    VTermPos cursor = neuroterm_cursor(t);
    for (int r = 0; r < t->rows; ++r) {
        for (int c = 0; c < t->cols;) {
            VTermScreenCell cell = {0};
            neuroterm_cell(t, c, r, &cell);
            int span = cell.width == 2 && c + 1 < t->cols ? 2 : 1;
            style.cursor = t->cursor_visible && cursor.row == r &&
                           cursor.col >= c && cursor.col < c + span;
            neuroterm_paint_cell(t->screen, &cell, c * CW, r * CH, CW, CH, span, &style, &painter);
            c += span;
        }
    }
    for (unsigned y = 0; y < d->var.yres; ++y)
        memcpy(d->map + (size_t)(y + d->var.yoffset) * d->fix.line_length + d->var.xoffset * 4,
               d->canvas + (size_t)y * d->var.xres, d->var.xres * 4);
    /* A DRM driver's fbdev emulation is not put back on screen by a VT switch
     * when the console is in KD_GRAPHICS mode, so the display would keep the
     * last frame of whatever had the VT before (an X server, say). Panning to
     * the current offset makes the fbdev helper take the display again. Not
     * every fbdev driver implements panning; those already show /dev/fb0. */
    if (!d->shown) {
        ioctl(d->fd, FBIOPAN_DISPLAY, &d->var);
        d->shown = 1;
    }
}

static struct winsize dimensions(struct display *d)
{
    return (struct winsize){.ws_row = d->var.yres / CH, .ws_col = d->var.xres / CW,
                            .ws_xpixel = d->var.xres, .ws_ypixel = d->var.yres};
}

static int session(struct display *d, neuroterm *t, int master, int signals, int active)
{
    char input[16384], output[4096];
    size_t pending = 0;
    int dirty = 1, hangup = 0;
    for (;;) {
        if (active && dirty) { paint(d, t); dirty = 0; }
        pending += neuroterm_read(t, input + pending, sizeof input - pending);
        struct pollfd fds[] = {{signals, POLLIN, 0},
            {STDIN_FILENO, active && pending < sizeof input ? POLLIN : 0, 0},
            {hangup ? -1 : master,
             (short)((pending < sizeof input ? POLLIN : 0) | (pending ? POLLOUT : 0)), 0}};
        int ready = poll(fds, 3, hangup ? 50 : -1);
        if (ready < 0) { if (errno == EINTR) continue; return -1; }
        if (!ready) { hangup = 0; continue; }
        if (fds[0].revents & POLLIN) {
            struct signalfd_siginfo sig;
            if (read(signals, &sig, sizeof sig) != sizeof sig) return -1;
            if (sig.ssi_signo == SIGUSR1) {
                active = 0;
                if (ioctl(0, VT_RELDISP, 1)) return -1;
            } else if (sig.ssi_signo == SIGUSR2) {
                if (ioctl(0, VT_RELDISP, VT_ACKACQ) || map_display(d)) return -1;
                struct winsize ws = dimensions(d);
                if (!neuroterm_resize(t, ws.ws_col, ws.ws_row) ||
                    ioctl(master, TIOCSWINSZ, &ws)) return -1;
                active = dirty = 1;
            } else if (sig.ssi_signo != SIGCHLD || sig.ssi_code == CLD_EXITED ||
                       sig.ssi_code == CLD_KILLED || sig.ssi_code == CLD_DUMPED) {
                return 0;
            }
            continue;
        }
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        if (fds[1].revents & POLLIN) {
            ssize_t n = read(0, input + pending, sizeof input - pending);
            if (n <= 0) return -1;
            pending += n;
        }
        if (fds[2].revents & POLLOUT) {
            ssize_t n = write(master, input, pending);
            if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
            if (n > 0) { pending -= n; memmove(input, input + n, pending); }
        }
        if (fds[2].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(master, output, sizeof output);
            /* No slave is open. login(1) does this on purpose: it calls
             * vhangup() and reopens its terminal before asking for the
             * password. Wait a moment and look again; the session ends when
             * the child exits (SIGCHLD above), not when the slave closes. */
            if (!n || (n < 0 && errno == EIO)) { hangup = 1; continue; }
            if (n < 0) { if (errno == EAGAIN || errno == EINTR) continue; return -1; }
            neuroterm_feed(t, output, n);
            dirty = 1;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: neuroterm-fb /absolute/program [arguments...]\n");
        return 2;
    }
    struct stat st;
    struct vt_mode saved_vt, mode = {.mode = VT_PROCESS, .relsig = SIGUSR1, .acqsig = SIGUSR2};
    struct termios cooked, raw;
    int saved_kd, saved_kb;
    if (fstat(0, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 4 ||
        minor(st.st_rdev) < 1 || minor(st.st_rdev) > 6 ||
        ioctl(0, VT_GETMODE, &saved_vt) || saved_vt.mode != VT_AUTO ||
        ioctl(0, KDGETMODE, &saved_kd) || saved_kd != KD_TEXT ||
        ioctl(0, KDGKBMODE, &saved_kb) || tcgetattr(0, &cooked)) {
        fprintf(stderr, "stdin must be an available Linux text console tty1 through tty6\n");
        return 1;
    }
    sigset_t blocked, oldmask;
    sigemptyset(&blocked);
    int events[] = {SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGCHLD};
    for (size_t i = 0; i < sizeof events / sizeof *events; ++i) sigaddset(&blocked, events[i]);
    if (sigprocmask(SIG_BLOCK, &blocked, &oldmask)) { perror("sigprocmask"); return 1; }
    int signals = signalfd(-1, &blocked, SFD_CLOEXEC);
    struct display d = {.fd = open("/dev/fb0", O_RDWR | O_CLOEXEC)};
    neuroterm t = {0};
    int rc = 1, vt = 0, kb = 0, kd = 0, tty = 0, master = -1;
    pid_t child = -1;
    if (signals < 0 || d.fd < 0 || map_display(&d)) { perror("framebuffer setup"); goto done; }
    char err[256];
    if (glyphs_init(0, 0, err, sizeof err)) { fprintf(stderr, "%s\n", err); goto done; }
    struct winsize ws = dimensions(&d);
    if (!neuroterm_init(&t, ws.ws_col, ws.ws_row)) goto done;
    raw = cooked;
    cfmakeraw(&raw);
    if (ioctl(0, VT_SETMODE, &mode)) goto fail;
    vt = 1;
    if (ioctl(0, KDSKBMODE, K_UNICODE)) goto fail;
    kb = 1;
    if (tcsetattr(0, TCSAFLUSH, &raw)) goto fail;
    tty = 1;
    if (ioctl(0, KDSETMODE, KD_GRAPHICS)) goto fail;
    kd = 1;
    struct vt_stat state;
    if (ioctl(0, VT_GETSTATE, &state)) goto fail;
    child = forkpty(&master, NULL, &cooked, &ws);
    if (child < 0) goto fail;
    if (!child) {
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
        if (setenv("TERM", "linux", 1)) _exit(126);
        execv(argv[1], argv + 1);
        perror("execv");
        _exit(127);
    }
    if (fcntl(master, F_SETFL, O_NONBLOCK) < 0 ||
        session(&d, &t, master, signals, state.v_active == minor(st.st_rdev))) goto fail;
    rc = 0;
    goto done;
fail:
    perror("neuroterm-fb");
done:
    if (master >= 0) close(master);
    if (tty && tcsetattr(0, TCSAFLUSH, &cooked)) rc = 1;
    if (kb && ioctl(0, KDSKBMODE, saved_kb)) rc = 1;
    if (kd && ioctl(0, KDSETMODE, saved_kd)) rc = 1;
    if (vt && ioctl(0, VT_SETMODE, &saved_vt)) rc = 1;
    if (child > 0) {
        int status;
        pid_t ended = waitpid(child, &status, WNOHANG);
        if (ended == child && WIFEXITED(status) && !rc) rc = WEXITSTATUS(status);
    }
    neuroterm_free(&t);
    unmap_display(&d);
    if (d.fd >= 0) close(d.fd);
    if (signals >= 0) close(signals);
    return rc;
}
