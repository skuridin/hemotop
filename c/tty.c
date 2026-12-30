// tty.c - Raw termios mode, kqueue/kevent64 event polling, escape sequence
// decoding, output, and terminal restoration (hemotop_tty_*).

#include "bridge_internal.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

// ===========================================================================
// Terminal: raw mode, size, event polling, write, monotonic clock
// ===========================================================================

typedef struct {
  struct termios saved;
  int raw;
  int screen_active;
  int sigpipe_saved;
  struct sigaction prev_sigpipe;
  volatile sig_atomic_t sig_winch;
  volatile sig_atomic_t sig_quit;
  volatile sig_atomic_t sig_installed; // legacy poll fallback only
  uint8_t buf[64];
  int len;
  int kq;
  int kq_sig_saved;
  struct sigaction kq_prev_sa[4];
  struct sigaction sig_prev_sa[4];
} hemotop_tty_state_t;
static hemotop_tty_state_t g_tty = {.kq = -1};
static const int g_kq_signals[4] = {SIGWINCH, SIGINT, SIGTERM, SIGHUP};
#define HEMOTOP_KQ_TIMER_IDENT 0xBAC701

static void on_sig_winch(int sig) {
  (void)sig;
  g_tty.sig_winch = 1;
}
static void on_sig_quit(int sig) {
  (void)sig;
  g_tty.sig_quit = 1;
}

// Legacy fallback used only if kqueue() setup fails. Saves the previous
// dispositions so hemotop_tty_leave() can restore them.
static void install_signal_handlers(void) {
  if (g_tty.sig_installed) return;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  for (int i = 0; i < 4; i++) {
    sa.sa_handler = (g_kq_signals[i] == SIGWINCH) ? on_sig_winch : on_sig_quit;
    sigaction(g_kq_signals[i], &sa, &g_tty.sig_prev_sa[i]);
  }
  g_tty.sig_installed = 1;
}

static void restore_fallback_signals(void) {
  if (!g_tty.sig_installed) return;
  for (int i = 0; i < 4; i++) {
    sigaction(g_kq_signals[i], &g_tty.sig_prev_sa[i], NULL);
  }
  g_tty.sig_installed = 0;
}

static void kq_restore_signals(void) {
  if (!g_tty.kq_sig_saved) return;
  for (int i = 0; i < 4; i++) {
    sigaction(g_kq_signals[i], &g_tty.kq_prev_sa[i], NULL);
  }
  g_tty.kq_sig_saved = 0;
}

static void kq_close(void) {
  if (g_tty.kq >= 0) {
    close(g_tty.kq);
    g_tty.kq = -1;
  }
  kq_restore_signals();
}

// Creates the kqueue, registers EVFILT_READ(STDIN_FILENO) and EVFILT_SIGNAL for
// SIGWINCH/SIGINT/SIGTERM/SIGHUP, and masks those four signals with SIG_IGN
// (restored in hemotop_tty_leave). Per XNU psignal(), EVFILT_SIGNAL knotes fire
// even when the signal disposition is SIG_IGN, so no async handler or
// self-pipe is needed. Returns 1 on success.
static int kq_setup(void) {
  if (g_tty.kq >= 0) return 1;
  if (!g_tty.kq_sig_saved) {
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    sigemptyset(&ign.sa_mask);
    ign.sa_handler = SIG_IGN;
    for (int i = 0; i < 4; i++) {
      if (sigaction(g_kq_signals[i], NULL, &g_tty.kq_prev_sa[i]) == 0) {
        sigaction(g_kq_signals[i], &ign, NULL);
      }
    }
    g_tty.kq_sig_saved = 1;
  }
  int kq = kqueue();
  if (kq < 0) {
    kq_restore_signals();
    return 0;
  }
  struct kevent64_s evs[5];
  EV_SET64(&evs[0], STDIN_FILENO, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, 0, 0, 0);
  for (int i = 0; i < 4; i++) {
    EV_SET64(&evs[1 + i], (uint64_t)g_kq_signals[i], EVFILT_SIGNAL,
             EV_ADD | EV_ENABLE, 0, 0, 0, 0, 0);
  }
  if (kevent64(kq, evs, 5, NULL, 0, 0, NULL) < 0) {
    close(kq);
    kq_restore_signals();
    return 0;
  }
  g_tty.kq = kq;
  return 1;
}

// One kevent64() call: arms a one-shot EVFILT_TIMER for timeout_ms (25 ms
// NOTE_LEEWAY coalescing tolerance when timeout_ms >= 200, exact when shorter)
// and blocks until stdin, a signal, or the timer fires.
// Returns 1 if the kqueue path ran (outcome in *stdin_ready / g_tty signal
// flags), 0 when the kqueue is unavailable.
static int kq_wait(int timeout_ms, int *stdin_ready) {
  if (stdin_ready != NULL) *stdin_ready = 0;
  if (g_tty.kq < 0) return 0;
  struct kevent64_s chg;
  uint32_t fflags = NOTE_NSECONDS;
  uint64_t leeway = 0;
  if (timeout_ms >= 200) {
    fflags |= (uint32_t)NOTE_LEEWAY;
    leeway = 25000000ULL; // 25 ms coalescing tolerance (same units as data)
  }
  EV_SET64(&chg, HEMOTOP_KQ_TIMER_IDENT, EVFILT_TIMER,
           EV_ADD | EV_ENABLE | EV_ONESHOT, fflags,
           (int64_t)timeout_ms * 1000000LL, 0, 0, 0);
  chg.ext[1] = leeway;
  struct kevent64_s evs[8];
  int n = kevent64(g_tty.kq, &chg, 1, evs, 8, 0, NULL);
  if (n < 0) return 1; // EINTR: caller loops and re-checks signal flags
  int timerFired = 0;
  for (int i = 0; i < n; i++) {
    if (evs[i].filter == EVFILT_READ && evs[i].ident == STDIN_FILENO) {
      if (stdin_ready != NULL) *stdin_ready = 1;
    } else if (evs[i].filter == EVFILT_TIMER &&
               evs[i].ident == HEMOTOP_KQ_TIMER_IDENT) {
      timerFired = 1;
    } else if (evs[i].filter == EVFILT_SIGNAL) {
      if (evs[i].ident == SIGWINCH) g_tty.sig_winch = 1;
      else g_tty.sig_quit = 1;
    }
  }
  if (!timerFired) {
    // Early return (input/signal): cancel the armed one-shot timer so it does
    // not linger as a stale wakeup on the next wait.
    struct kevent64_s del;
    EV_SET64(&del, HEMOTOP_KQ_TIMER_IDENT, EVFILT_TIMER, EV_DELETE, 0, 0, 0, 0, 0);
    (void)kevent64(g_tty.kq, &del, 1, NULL, 0, 0, NULL);
  }
  return 1;
}

static int write_all_fd(int fd, const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, data + off, len - off);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno == EAGAIN) {
      // Another program can leave the terminal nonblocking. Wait like a
      // blocking write would. /dev/tty cannot be polled and reports POLLNVAL.
      struct pollfd pfd = {.fd = fd, .events = POLLOUT};
      int ready = poll(&pfd, 1, -1);
      if (ready < 0 && errno == EINTR) continue;
      if (ready > 0 && (pfd.revents & POLLNVAL) == 0) continue;
    }
    return 0;
  }
  return 1;
}

int32_t hemotop_tty_write(const uint8_t *data, size_t len) {
  if (len == 0) return 1;
  if (data == NULL) return 0;
  return write_all_fd(STDOUT_FILENO, data, len) ? 1 : 0;
}

int32_t hemotop_tty_enter(void) {
  if (g_tty.raw) return 1;
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;
  if (tcgetattr(STDIN_FILENO, &g_tty.saved) != 0) return 0;
  // Keep write failures recoverable through the final screen restoration.
  struct sigaction ign = {0};
  sigemptyset(&ign.sa_mask);
  ign.sa_handler = SIG_IGN;
  if (sigaction(SIGPIPE, &ign, &g_tty.prev_sigpipe) != 0) return 0;
  g_tty.sigpipe_saved = 1;
  g_tty.len = 0;
  g_tty.sig_winch = 0;
  g_tty.sig_quit = 0;
  if (!kq_setup()) {
    install_signal_handlers(); // fallback: legacy poll + handlers
  }
  struct termios raw = g_tty.saved;
  raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
  raw.c_oflag &= ~(tcflag_t)(OPOST);
  raw.c_cflag |= (tcflag_t)(CS8);
  raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
    hemotop_tty_leave();
    return 0;
  }
  g_tty.raw = 1;
  static const uint8_t enter_seq[] = "\x1b[?1049h\x1b[?25l";
  // A partial write may already have switched screens.
  g_tty.screen_active = 1;
  if (!write_all_fd(STDOUT_FILENO, enter_seq, sizeof(enter_seq) - 1)) {
    hemotop_tty_leave();
    return 0;
  }
  return 1;
}

void hemotop_tty_leave(void) {
  if (g_tty.raw) {
    // TCSANOW: restoring the terminal must never block on output drain (e.g.
    // if the terminal is flow-controlled or the pty peer is not reading).
    while (tcsetattr(STDIN_FILENO, TCSANOW, &g_tty.saved) < 0 && errno == EINTR) {}
    g_tty.raw = 0;
  }
  if (g_tty.screen_active) {
    static const uint8_t leave_seq[] = "\x1b[?25h\x1b[?1049l";
    write_all_fd(STDOUT_FILENO, leave_seq, sizeof(leave_seq) - 1);
    g_tty.screen_active = 0;
  }
  kq_close();
  restore_fallback_signals();
  if (g_tty.sigpipe_saved) {
    sigaction(SIGPIPE, &g_tty.prev_sigpipe, NULL);
    g_tty.sigpipe_saved = 0;
  }
  g_tty.len = 0;
}

int32_t hemotop_tty_size(int32_t *cols, int32_t *rows) {
  if (cols == NULL || rows == NULL) return 0;
  *cols = 0;
  *rows = 0;
  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) {
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0) return 0;
  }
  if (ws.ws_col == 0 || ws.ws_row == 0) return 0;
  *cols = (int32_t)ws.ws_col;
  *rows = (int32_t)ws.ws_row;
  return 1;
}

static void tty_consume(int n) {
  if (n >= g_tty.len) {
    g_tty.len = 0;
    return;
  }
  memmove(g_tty.buf, g_tty.buf + n, (size_t)(g_tty.len - n));
  g_tty.len -= n;
}

// Reads more bytes into g_tty.buf. Returns 1 if bytes appended, -1 on EOF,
// 0 on timeout / signal / no data.
static int tty_read_more(int timeout_ms) {
  if (g_tty.len >= (int)sizeof(g_tty.buf)) return 0;
  if (g_tty.kq >= 0 && timeout_ms > 0) {
    int ready = 0;
    if (!kq_wait(timeout_ms, &ready)) return 0;
    if (g_tty.sig_quit || g_tty.sig_winch) return 0;
    if (!ready) return 0;
  } else {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return 0; // EINTR: caller re-checks signal flags
    if (pr == 0) return 0;
  }
  ssize_t n = read(STDIN_FILENO, g_tty.buf + g_tty.len,
                   sizeof(g_tty.buf) - (size_t)g_tty.len);
  if (n > 0) {
    g_tty.len += (int)n;
    return 1;
  }
  if (n == 0) return -1;
  if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
  return -1;
}

// Waits briefly for `need` buffered bytes. Returns 1 if available, 0 on
// timeout, or -2 when a signal is pending.
static int tty_need_bytes(int need) {
  if (g_tty.len >= need) return 1;
  tty_read_more(25);
  if (g_tty.sig_quit || g_tty.sig_winch) return -2;
  return g_tty.len >= need ? 1 : 0;
}

static int csi_find_final(void) {
  for (int i = 2; i < g_tty.len && i < 16; i++) {
    uint8_t c = g_tty.buf[i];
    if (c >= 0x40 && c <= 0x7e) return i;
  }
  return -1;
}

// Decodes one event from g_tty.buf. Returns:
//   >= 0: event code (arg set for HEMOTOP_TTY_EVENT_CHAR), bytes consumed
//   -1:   nothing consumed (buffer empty)
//   -2:   signal pending — retry after handling flags
//   -3:   ignored byte/sequence consumed, caller loops without waiting
static int tty_decode(int32_t *arg) {
  if (g_tty.len <= 0) return -1;
  uint8_t b0 = g_tty.buf[0];
  if (b0 != 0x1b) {
    tty_consume(1);
    switch (b0) {
      case 0x03: return HEMOTOP_TTY_EVENT_QUIT; // Ctrl+C
      case '\r':
      case '\n': return HEMOTOP_TTY_EVENT_ENTER;
      case ' ': return HEMOTOP_TTY_EVENT_SPACE;
      case 0x7f:
      case 0x08: return HEMOTOP_TTY_EVENT_BACKSPACE;
      default:
        // Only the state layer knows whether q/j/k/g/G are search text.
        if (b0 >= 0x21 && b0 <= 0x7e) {
          *arg = (int32_t)b0;
          return HEMOTOP_TTY_EVENT_CHAR;
        }
        return -3;
    }
  }
  // Escape sequence or lone Esc.
  int have = tty_need_bytes(2);
  if (have == -2) return -2;
  if (have == 0) {
    tty_consume(1);
    return HEMOTOP_TTY_EVENT_ESCAPE;
  }
  uint8_t b1 = g_tty.buf[1];
  if (b1 != '[' && b1 != 'O') {
    tty_consume(1);
    return HEMOTOP_TTY_EVENT_ESCAPE;
  }
  have = tty_need_bytes(3);
  if (have == -2) return -2;
  if (have == 0) {
    tty_consume(1);
    return HEMOTOP_TTY_EVENT_ESCAPE;
  }
  if (b1 == 'O') {
    uint8_t b2 = g_tty.buf[2];
    tty_consume(3);
    switch (b2) {
      case 'A': return HEMOTOP_TTY_EVENT_UP;
      case 'B': return HEMOTOP_TTY_EVENT_DOWN;
      case 'C': return HEMOTOP_TTY_EVENT_RIGHT;
      case 'D': return HEMOTOP_TTY_EVENT_LEFT;
      case 'H': return HEMOTOP_TTY_EVENT_HOME;
      case 'F': return HEMOTOP_TTY_EVENT_END;
      default: return -3;
    }
  }
  // CSI: final byte in 0x40..0x7e.
  int idx = csi_find_final();
  if (idx < 0) {
    if (g_tty.len >= 16) {
      tty_consume(2);
      return -3;
    }
    if (tty_need_bytes(g_tty.len + 1) == -2) return -2;
    idx = csi_find_final();
    if (idx < 0) {
      // Incomplete sequence: treat the ESC as a standalone Escape.
      tty_consume(1);
      return HEMOTOP_TTY_EVENT_ESCAPE;
    }
  }
  uint8_t finalByte = g_tty.buf[idx];
  char params[16];
  int plen = idx - 2;
  if (plen < 0) plen = 0;
  if (plen > 15) plen = 15;
  memcpy(params, g_tty.buf + 2, (size_t)plen);
  params[plen] = '\0';
  int p0 = atoi(params);
  tty_consume(idx + 1);
  switch (finalByte) {
    case 'A': return HEMOTOP_TTY_EVENT_UP;
    case 'B': return HEMOTOP_TTY_EVENT_DOWN;
    case 'C': return HEMOTOP_TTY_EVENT_RIGHT;
    case 'D': return HEMOTOP_TTY_EVENT_LEFT;
    case 'H': return HEMOTOP_TTY_EVENT_HOME;
    case 'F': return HEMOTOP_TTY_EVENT_END;
    case '~':
      if (p0 == 1 || p0 == 7) return HEMOTOP_TTY_EVENT_HOME;
      if (p0 == 4 || p0 == 8) return HEMOTOP_TTY_EVENT_END;
      if (p0 == 5) return HEMOTOP_TTY_EVENT_PAGE_UP;
      if (p0 == 6) return HEMOTOP_TTY_EVENT_PAGE_DOWN;
      return -3;
    default:
      return -3;
  }
}

int32_t hemotop_tty_poll_event(int32_t timeout_ms, int32_t *arg) {
  int32_t dummy = 0;
  if (arg == NULL) arg = &dummy;
  *arg = 0;
  if (timeout_ms < 0) timeout_ms = 0;
  int wait_ms = timeout_ms;
  for (;;) {
    if (g_tty.sig_quit) {
      g_tty.sig_quit = 0;
      return HEMOTOP_TTY_EVENT_QUIT;
    }
    if (g_tty.sig_winch) {
      g_tty.sig_winch = 0;
      return HEMOTOP_TTY_EVENT_RESIZE;
    }
    if (g_tty.len > 0) {
      int32_t a = 0;
      int ev = tty_decode(&a);
      if (ev == -2) continue;
      if (ev >= 0) {
        *arg = a;
        return ev;
      }
      if (ev == -3) {
        // Ignored byte consumed; keep draining then check for more input.
        wait_ms = 0;
        continue;
      }
      // ev == -1: fall through to read more.
    }
    int r = tty_read_more(g_tty.len == 0 ? wait_ms : 0);
    if (r < 0) return HEMOTOP_TTY_EVENT_QUIT;
    if (g_tty.sig_quit || g_tty.sig_winch) continue;
    if (g_tty.len == 0) return HEMOTOP_TTY_EVENT_NONE;
    wait_ms = 0;
  }
}

void hb_tty_reset(void) {
  memset(&g_tty, 0, sizeof(g_tty));
  g_tty.kq = -1;
}
