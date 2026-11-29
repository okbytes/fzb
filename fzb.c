/*
 * fzb - minimal single-file terminal line picker
 *
 * Draws one inline picker below the prompt on /dev/tty and prints the chosen
 * line to stdout. Optional NUL framing (zero flags):
 *   text           displays "text", prints "text"
 *   val\0disp      displays "disp", prints "val"
 *   val\0\0disp    same, and starts the cursor on this line
 *   \0disp         non-selectable dim header row (skipped by navigation)
 */

#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

enum { ESC_DELAY_MS = 100, CPR_TIMEOUT_MS = 500, TAB_STOP = 8 };

static const char SGR_RESET[]   = "\x1b[0m";
static const char SGR_POINTER[] = "\x1b[;1;32m";
static const char SGR_CURRENT[] = "\x1b[;32m";
static const char SGR_NORMAL[]  = "\x1b[;37m";
static const char SGR_HEADER[]  = "\x1b[;2;37m";

typedef struct { char *data; size_t len, cap; } buf_t;
typedef struct { const char *val, *disp; size_t val_len, disp_len; bool header; } item_t;
typedef struct { item_t *v; size_t len, cap; } item_vec_t;
typedef struct { int item; bool current; } row_state_t;

typedef struct {
	int fd, cy, off, h0, h, width, col, y;
	bool started;
	item_vec_t items;
	row_state_t *drawn;
	size_t drawn_len;
	buf_t buf;
} picker_t;

typedef enum {
	ACT_NONE = 0, ACT_UP, ACT_DOWN, ACT_PAGE_UP, ACT_PAGE_DOWN,
	ACT_TOP, ACT_BOTTOM, ACT_ACCEPT, ACT_ABORT, ACT_REDRAW
} action_t;

static struct {
	int fd;
	struct termios orig;
	bool raw_active;
} tty_state = { .fd = -1 };

static volatile sig_atomic_t got_winch = 0, got_quit = 0;
static void on_sigwinch(int sig) { (void)sig; got_winch = 1; }
static void on_sigquit(int sig)  { (void)sig; got_quit = 1; }

static void tty_restore(void) {
	if (tty_state.raw_active && tty_state.fd >= 0) {
		tcsetattr(tty_state.fd, TCSANOW, &tty_state.orig);
		tty_state.raw_active = false;
	}
}

static void *xrealloc(void *ptr, size_t size) {
	void *p = realloc(ptr, size ? size : 1);
	if (!p) {
		tty_restore();
		fprintf(stderr, "fzb: out of memory\n");
		exit(2);
	}
	return p;
}

static void buf_add(buf_t *b, const void *src, size_t n) {
	if (n == 0) return;
	if (n > SIZE_MAX - b->len) xrealloc(NULL, SIZE_MAX);
	size_t need = b->len + n;
	if (need > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < need) cap = (cap <= SIZE_MAX / 2) ? cap * 2 : need;
		b->data = xrealloc(b->data, cap);
		b->cap = cap;
	}
	memcpy(b->data + b->len, src, n);
	b->len += n;
}

static void buf_str(buf_t *b, const char *s) { buf_add(b, s, strlen(s)); }

static void buf_fmt(buf_t *b, const char *fmt, ...) {
	char tmp[64];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n > 0 && (size_t)n < sizeof(tmp)) buf_add(b, tmp, (size_t)n);
}

static int write_all(int fd, const void *data, size_t len) {
	const char *p = data;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static bool read_stdin_all(buf_t *out) {
	char tmp[8192];
	for (;;) {
		ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
		if (n < 0) {
			if (errno == EINTR) continue;
			fprintf(stderr, "fzb: read stdin: %s\n", strerror(errno));
			return false;
		}
		if (n == 0) return true;
		buf_add(out, tmp, (size_t)n);
	}
}

static void push_item(item_vec_t *list, const char *line, size_t len, int *init_cy) {
	if (list->len == list->cap) {
		size_t next = list->cap ? list->cap * 2 : 64;
		if (next > SIZE_MAX / sizeof(item_t)) xrealloc(NULL, SIZE_MAX);
		list->v = xrealloc(list->v, next * sizeof(item_t));
		list->cap = next;
	}
	item_t it = { .val = line, .val_len = len, .disp = line, .disp_len = len };
	const char *nul = len > 0 ? memchr(line, '\0', len) : NULL;
	if (nul == line) {
		it.val_len = 0;
		it.disp = line + 1;
		it.disp_len = len - 1;
		it.header = true;
	} else if (nul) {
		size_t vlen = (size_t)(nul - line);
		it.val_len = vlen;
		if (vlen + 1 < len && nul[1] == '\0') {
			it.disp = nul + 2;
			it.disp_len = len - vlen - 2;
			if (*init_cy < 0) *init_cy = (int)list->len;
		} else {
			it.disp = nul + 1;
			it.disp_len = len - vlen - 1;
		}
	}
	list->v[list->len++] = it;
}

static int parse_items(const char *data, size_t len, item_vec_t *list, int *init_cy) {
	if (len > 0 && data[len - 1] == '\n') len--; /* match fzf: trim one trailing '\n' */
	*init_cy = -1;
	for (size_t pos = 0;;) {
		const char *nl = (pos < len) ? memchr(data + pos, '\n', len - pos) : NULL;
		size_t line_len = nl ? (size_t)(nl - (data + pos)) : (len - pos);
		push_item(list, data + pos, line_len, init_cy);
		if (!nl) break;
		pos = (size_t)(nl - data) + 1;
	}
	for (size_t i = 0; i < list->len; i++) {
		if (!list->v[i].header) {
			if (*init_cy < 0) *init_cy = (int)i;
			return 0;
		}
	}
	return -1;
}

static size_t utf8_len(const uint8_t *s, size_t len) {
	mbstate_t st = {0};
	size_t n = mbrtowc(NULL, (const char *)s, len, &st);
	return (n == 0 || n == (size_t)-1 || n == (size_t)-2) ? 1 : n;
}

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void tty_size(int fd, int *rows, int *cols) {
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
		*rows = ws.ws_row;
		*cols = ws.ws_col;
		return;
	}
	*rows = 24;
	*cols = 80;
}

/* pselect works on macOS /dev/tty where poll() does not. */
static bool tty_readable(int fd, int timeout_ms) {
	if (fd < 0 || fd >= FD_SETSIZE) return false;
	int64_t deadline = now_ms() + timeout_ms;
	for (;;) {
		int64_t rem = deadline - now_ms();
		if (rem < 0) rem = 0;
		struct timespec ts = { .tv_sec = (time_t)(rem / 1000),
		                       .tv_nsec = (long)((rem % 1000) * 1000000L) };
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		int n = pselect(fd + 1, &rfds, NULL, NULL, &ts, NULL);
		if (n < 0 && errno == EINTR) continue;
		return n > 0 && FD_ISSET(fd, &rfds);
	}
}

static int tty_read_chunk(int fd, buf_t *b) {
	char tmp[1024];
	for (;;) {
		ssize_t n = read(fd, tmp, sizeof(tmp));
		if (n < 0) {
			if (errno == EINTR) continue;
			fprintf(stderr, "fzb: read /dev/tty: %s\n", strerror(errno));
			return -1;
		}
		if (n == 0) {
			fprintf(stderr, "fzb: read /dev/tty: end of input\n");
			return -1;
		}
		buf_add(b, tmp, (size_t)n);
		return 0;
	}
}

/* Query cursor position with \e[6n; extract 0-based column while keeping typeahead. */
static int tty_cursor_column(int fd, buf_t *typed) {
	static const char dsr[] = "\x1b[?25l\x1b[6n";
	if (write_all(fd, dsr, sizeof(dsr) - 1) < 0) return 0;
	int64_t deadline = now_ms() + CPR_TIMEOUT_MS;
	for (;;) {
		int64_t rem = deadline - now_ms();
		if (rem <= 0 || !tty_readable(fd, (int)rem)) break;
		if (tty_read_chunk(fd, typed) < 0) break;
		for (size_t i = 0; i + 4 < typed->len; i++) {
			if (typed->data[i] != '\x1b' || typed->data[i + 1] != '[') continue;
			size_t k = i + 2;
			if (typed->data[k] < '0' || typed->data[k] > '9') continue;
			while (k < typed->len && typed->data[k] >= '0' && typed->data[k] <= '9') k++;
			if (k >= typed->len || typed->data[k] != ';') continue;
			if (++k >= typed->len || typed->data[k] < '0' || typed->data[k] > '9') continue;
			long col = 0;
			while (k < typed->len && typed->data[k] >= '0' && typed->data[k] <= '9') {
				if (col < 1000000) col = col * 10 + (typed->data[k] - '0');
				k++;
			}
			if (k < typed->len && typed->data[k] == 'R') {
				size_t end = k + 1, tail = typed->len - end;
				if (tail > 0) memmove(typed->data + i, typed->data + end, tail);
				typed->len -= (end - i);
				return col > 0 ? (int)(col - 1) : 0;
			}
		}
	}
	return 0;
}

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void picker_flush(picker_t *p) {
	if (p->buf.len == 0) return;
	/* Wrap frame in synchronized-update (2026) and disable autowrap (?7l). */
	static const char pre[]  = "\x1b[?2026h\x1b[?7l\x1b[?25l";
	static const char post[] = "\x1b[?7h\x1b[?2026l";
	write_all(p->fd, pre, sizeof(pre) - 1);
	write_all(p->fd, p->buf.data, p->buf.len);
	write_all(p->fd, post, sizeof(post) - 1);
	p->buf.len = 0;
}

static void move_to(picker_t *p, int r) {
	if (r > p->y) buf_fmt(&p->buf, "\x1b[%dB", r - p->y);
	else if (r < p->y) buf_fmt(&p->buf, "\x1b[%dA", p->y - r);
	buf_add(&p->buf, "\r", 1);
	p->y = r;
}

static void emit_sgr(buf_t *b, const char *seq, size_t len,
                     const char *base_sgr, const char *fg_restore) {
	if (len == 3 || (len == 4 && seq[2] == '0')) {
		buf_str(b, base_sgr);
	} else if (len == 5 && memcmp(seq, "\x1b[39m", 5) == 0) {
		buf_str(b, fg_restore);
	} else if (len > 4 && seq[2] == '0' && seq[3] == ';') {
		buf_str(b, base_sgr);
		buf_str(b, "\x1b[");
		buf_add(b, seq + 4, len - 4);
	} else {
		buf_add(b, seq, len);
	}
}

static void write_row(picker_t *p, row_state_t r) {
	const item_t *it = &p->items.v[r.item];
	const char *base_sgr   = r.current ? SGR_CURRENT : (it->header ? SGR_HEADER : SGR_NORMAL);
	const char *fg_restore = r.current ? "\x1b[32m" : "\x1b[37m";

	if (r.current) {
		buf_str(&p->buf, SGR_POINTER);
		buf_str(&p->buf, "*");
		buf_str(&p->buf, SGR_NORMAL);
		buf_str(&p->buf, " ");
		buf_str(&p->buf, SGR_CURRENT);
	} else {
		buf_str(&p->buf, SGR_RESET);
		buf_str(&p->buf, "  ");
		buf_str(&p->buf, base_sgr);
	}

	int limit = p->width - 2;
	if (limit <= 0) { buf_str(&p->buf, SGR_RESET); return; }
	int ew = limit < 2 ? limit : 2;
	int w = 0, cut_width = 0;
	size_t cut_buf_len = (size_t)-1;
	const char *s = it->disp;
	size_t slen = it->disp_len;

	for (size_t pos = 0; pos < slen;) {
		unsigned char ch = (unsigned char)s[pos];
		if (ch == 0x1b) {
			if (pos + 1 < slen && s[pos + 1] == '[') {
				size_t k = pos + 2;
				while (k < slen && ((s[k] >= '0' && s[k] <= '9') ||
				       s[k] == ';' || s[k] == ':'))
					k++;
				if (k < slen && s[k] == 'm') {
					emit_sgr(&p->buf, s + pos, k - pos + 1, base_sgr, fg_restore);
					pos = k + 1;
					continue;
				}
			}
			pos++; /* drop non-SGR ESC so control codes render safely as text */
			continue;
		}
		if (ch == '\t' || ch == '\r') {
			int gw = (ch == '\t') ? (TAB_STOP - (w % TAB_STOP)) : 1;
			if (cut_buf_len == (size_t)-1 && w + gw > limit - ew) {
				cut_buf_len = p->buf.len;
				cut_width = w;
			}
			if (w + gw > limit) goto truncate;
			if (ch == '\t') {
				for (int i = 0; i < gw; i++) buf_add(&p->buf, " ", 1);
			} else {
				buf_str(&p->buf, "\x1b[2m\xe2\x90\x8d"); /* dim '␍' */
				buf_str(&p->buf, base_sgr);
			}
			w += gw;
			pos++;
			continue;
		}

		mbstate_t st = {0};
		wchar_t wc = 0;
		size_t step = mbrtowc(&wc, s + pos, slen - pos, &st);
		if (step == 0 || step == (size_t)-1 || step == (size_t)-2) { pos++; continue; }
		if (wc < 0x20 || wc == 0x7f || (wc >= 0x80 && wc <= 0x9f)) {
			pos += step;
			continue;
		}
		int gw = wcwidth(wc);
		if (gw < 0) gw = (wc >= 0x1f000) ? 2 : 1;
		if (gw > 0) {
			if (cut_buf_len == (size_t)-1 && w + gw > limit - ew) {
				cut_buf_len = p->buf.len;
				cut_width = w;
			}
			if (w + gw > limit) goto truncate;
		}
		buf_add(&p->buf, s + pos, step);
		w += gw;
		pos += step;
	}
done:
	buf_str(&p->buf, SGR_RESET);
	if (w < limit) buf_str(&p->buf, "\x1b[K");
	return;
truncate:
	if (cut_buf_len != (size_t)-1) p->buf.len = cut_buf_len;
	buf_str(&p->buf, base_sgr);
	for (int i = 0; i < ew; i++) buf_str(&p->buf, "\xc2\xb7");
	w = cut_width + ew;
	goto done;
}

static void picker_scroll(picker_t *p) {
	int n = (int)p->items.len, h = p->h;
	int min_off = p->cy - h + 1;
	if (min_off < 0) min_off = 0;
	int max_off = (p->cy < n - h) ? p->cy : n - h;
	if (max_off < 0) max_off = 0;
	p->off = clamp_int(p->off, min_off, max_off);
	int ctx = (h / 2 < 3) ? h / 2 : 3;
	while (p->off > min_off && (p->cy - p->off) < ctx && (h - (p->cy - p->off) - 1) >= ctx)
		p->off--;
	while (p->off < max_off && (h - (p->cy - p->off) - 1) < ctx && (p->cy - p->off) >= ctx)
		p->off++;
}

static void picker_draw(picker_t *p, bool all) {
	picker_scroll(p);
	if (p->drawn_len != (size_t)p->h) {
		p->drawn = xrealloc(p->drawn, (size_t)p->h * sizeof(row_state_t));
		p->drawn_len = (size_t)p->h;
		all = true;
	}
	for (int r = 0; r < p->h; r++) {
		row_state_t want = { p->off + r, (p->off + r) == p->cy };
		if (all || p->drawn[r].item != want.item || p->drawn[r].current != want.current) {
			p->drawn[r] = want;
			move_to(p, r);
			write_row(p, want);
		}
	}
}

static void picker_start(picker_t *p, int col) {
	p->col = col;
	if (col > 0) buf_str(&p->buf, "\n\x1b[G");
	buf_str(&p->buf, "\x1b[J");
	for (int i = 0; i < p->h - 1; i++) buf_str(&p->buf, "\n\x1b[G");
	if (p->h > 1) buf_fmt(&p->buf, "\x1b[%dA", p->h - 1);
	p->started = true;
	picker_draw(p, true);
	picker_flush(p);
}

static void picker_redraw(picker_t *p) {
	int rows, cols;
	tty_size(p->fd, &rows, &cols);
	move_to(p, 0);
	buf_str(&p->buf, "\x1b[J");
	p->h = (rows < p->h0) ? rows : p->h0;
	p->width = cols;
	if (p->h > 1) buf_fmt(&p->buf, "\x1b[%dB\x1b[%dA", p->h - 1, p->h - 1);
	picker_draw(p, true);
	picker_flush(p);
}

static int find_sel(const picker_t *p, int from, int dir) {
	int n = (int)p->items.len;
	for (int i = from; i >= 0 && i < n; i += dir)
		if (!p->items.v[i].header) return i;
	return -1;
}

static void picker_move(picker_t *p, action_t a) {
	int n = (int)p->items.len;
	int page = (p->h - 1 > 1) ? p->h - 1 : 1;
	int next = -1;
	switch (a) {
	case ACT_UP:        next = find_sel(p, p->cy - 1, -1); break;
	case ACT_DOWN:      next = find_sel(p, p->cy + 1, 1); break;
	case ACT_TOP:       next = find_sel(p, 0, 1); if (next >= 0 && next < p->h) p->off = 0; break;
	case ACT_BOTTOM:    next = find_sel(p, n - 1, -1); break;
	case ACT_PAGE_UP: {
		int t = clamp_int(p->cy - page, 0, n - 1);
		next = find_sel(p, t, -1);
		if (next < 0) next = find_sel(p, t + 1, 1);
		break;
	}
	case ACT_PAGE_DOWN: {
		int t = clamp_int(p->cy + page, 0, n - 1);
		next = find_sel(p, t, 1);
		if (next < 0) next = find_sel(p, t - 1, -1);
		break;
	}
	default: break;
	}
	if (next >= 0) p->cy = next;
}

static const struct { const char *seq; action_t act; } ESC_KEYS[] = {
	{"A", ACT_UP}, {"1;1A", ACT_UP}, {"1;3A", ACT_UP}, {"1;9A", ACT_UP}, {"1;11A", ACT_UP},
	{"B", ACT_DOWN}, {"1;1B", ACT_DOWN}, {"1;3B", ACT_DOWN}, {"1;9B", ACT_DOWN}, {"1;11B", ACT_DOWN},
	{"5~", ACT_PAGE_UP}, {"6~", ACT_PAGE_DOWN},
	{"H", ACT_TOP}, {"1~", ACT_TOP}, {"7~", ACT_TOP},
	{"F", ACT_BOTTOM}, {"4~", ACT_BOTTOM}, {"8~", ACT_BOTTOM},
};

static int seq_end(const uint8_t *b, size_t len) {
	bool digits = true;
	for (size_t i = 2; i < len; i++) {
		uint8_t c = b[i];
		if ((c >= 0x40 && c <= 0x7e) || (c == '$' && digits && i > 2)) return (int)(i + 1);
		if (c < 0x20 || c > 0x3f) return -1;
		digits = digits && (c >= '0' && c <= '9');
	}
	return 0;
}

static bool incomplete(const uint8_t *b, size_t len) {
	for (size_t i = len; i > 0; i--) {
		if (b[i - 1] == 0x1b) {
			size_t idx = i - 1;
			if (idx == len - 1) return true;
			return (b[idx + 1] == '[' || b[idx + 1] == 'O') &&
			       seq_end(b + idx, len - idx) == 0;
		}
	}
	return false;
}

static action_t esc_key(const uint8_t *b, size_t len, size_t *consumed) {
	size_t alt = 0;
	if (len > 2 && b[1] == 0x1b) { b++; len--; alt = 1; }
	if (len == 1) { *consumed = 1; return ACT_ABORT; }
	if (b[1] == 0x1b) { *consumed = alt + 2; return ACT_ABORT; }
	if (b[1] != '[' && b[1] != 'O') {
		*consumed = alt + 1 + utf8_len(b + 1, len - 1);
		return ACT_NONE;
	}
	int end = seq_end(b, len);
	if (end <= 0) { *consumed = alt + 2; return ACT_NONE; }
	size_t slen = (size_t)(end - 2);
	for (size_t i = 0; i < sizeof(ESC_KEYS) / sizeof(ESC_KEYS[0]); i++) {
		if (strlen(ESC_KEYS[i].seq) == slen && memcmp(b + 2, ESC_KEYS[i].seq, slen) == 0) {
			*consumed = alt + (size_t)end;
			return ESC_KEYS[i].act;
		}
	}
	*consumed = (end <= 4) ? alt + 2 : alt + (size_t)end;
	return ACT_NONE;
}

static action_t next_key(const uint8_t *b, size_t len, size_t *consumed) {
	*consumed = 1;
	switch (b[0]) {
	case 0x1b: return esc_key(b, len, consumed);
	case 'j': case 'j' & 0x1f: case 'n' & 0x1f: return ACT_DOWN;
	case 'k': case 'k' & 0x1f: case 'p' & 0x1f: return ACT_UP;
	case 'g': return ACT_TOP;
	case 'G': return ACT_BOTTOM;
	case '\r': return ACT_ACCEPT;
	case 'q': case 'c' & 0x1f: case 'g' & 0x1f: case 'q' & 0x1f: case 'd' & 0x1f:
		return ACT_ABORT;
	case 'l' & 0x1f: return ACT_REDRAW;
	default: *consumed = utf8_len(b, len); return ACT_NONE;
	}
}

static int process_keys(picker_t *p, const uint8_t *b, size_t len) {
	while (len > 0) {
		size_t n = 0;
		action_t a = next_key(b, len, &n);
		b += n;
		len -= n;
		if (a == ACT_ACCEPT) return 0;
		if (a == ACT_ABORT) return 130;
		if (a == ACT_REDRAW) picker_redraw(p);
		else picker_move(p, a);
	}
	picker_draw(p, false);
	picker_flush(p);
	return -1;
}

static int pick(item_vec_t items, int init_cy, int *chosen_out) {
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	if (fd < 0) { fprintf(stderr, "fzb: open /dev/tty: %s\n", strerror(errno)); return 2; }
	tty_state.fd = fd;

	sigset_t block_set, orig_mask;
	sigemptyset(&block_set);
	sigaddset(&block_set, SIGINT);  sigaddset(&block_set, SIGTERM);
	sigaddset(&block_set, SIGHUP);  sigaddset(&block_set, SIGQUIT);
	sigaddset(&block_set, SIGWINCH);
	sigprocmask(SIG_BLOCK, &block_set, &orig_mask);

	struct sigaction sa_quit = {0}, sa_winch = {0};
	sa_quit.sa_handler = on_sigquit; sa_quit.sa_mask = block_set;
	sa_winch.sa_handler = on_sigwinch; sa_winch.sa_mask = block_set;
	sigaction(SIGINT, &sa_quit, NULL);  sigaction(SIGTERM, &sa_quit, NULL);
	sigaction(SIGHUP, &sa_quit, NULL);  sigaction(SIGQUIT, &sa_quit, NULL);
	sigaction(SIGWINCH, &sa_winch, NULL);

	if (tcgetattr(fd, &tty_state.orig) < 0) {
		fprintf(stderr, "fzb: /dev/tty: %s\n", strerror(errno));
		close(fd); tty_state.fd = -1;
		sigprocmask(SIG_SETMASK, &orig_mask, NULL);
		return 2;
	}
	struct termios raw = tty_state.orig;
	cfmakeraw(&raw);
	raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &raw) < 0) {
		fprintf(stderr, "fzb: /dev/tty: %s\n", strerror(errno));
		close(fd); tty_state.fd = -1;
		sigprocmask(SIG_SETMASK, &orig_mask, NULL);
		return 2;
	}
	tty_state.raw_active = true;

	int rows, cols;
	tty_size(fd, &rows, &cols);
	int h = ((int)items.len < rows) ? (int)items.len : rows;
	picker_t p = { .fd = fd, .items = items, .cy = init_cy, .h0 = h, .h = h, .width = cols };
	buf_t keybuf = {0};
	picker_start(&p, tty_cursor_column(fd, &keybuf));

	int rc = 2;
	for (;;) {
		if (keybuf.len > 0) {
			while (incomplete((const uint8_t *)keybuf.data, keybuf.len) &&
			       tty_readable(fd, ESC_DELAY_MS)) {
				if (tty_read_chunk(fd, &keybuf) < 0) goto done;
			}
			int res = process_keys(&p, (const uint8_t *)keybuf.data, keybuf.len);
			keybuf.len = 0;
			if (res >= 0) { rc = res; goto done; }
		}
		if (got_quit) { rc = 130; goto done; }
		if (got_winch) { got_winch = 0; picker_redraw(&p); continue; }
		if (fd >= FD_SETSIZE) {
			fprintf(stderr, "fzb: /dev/tty fd exceeds FD_SETSIZE\n");
			goto done;
		}
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		int n = pselect(fd + 1, &rfds, NULL, NULL, NULL, &orig_mask);
		if (n < 0 && errno != EINTR) {
			fprintf(stderr, "fzb: select /dev/tty: %s\n", strerror(errno));
			goto done;
		}
		if (got_quit) { rc = 130; goto done; }
		if (got_winch) { got_winch = 0; picker_redraw(&p); }
		if (n > 0 && FD_ISSET(fd, &rfds) && tty_read_chunk(fd, &keybuf) < 0) goto done;
	}
done:
	*chosen_out = p.cy;
	if (p.started) {
		move_to(&p, 0);
		buf_str(&p.buf, "\x1b[J");
		if (p.col > 0) buf_fmt(&p.buf, "\x1b[A\x1b[%dG", p.col + 1);
	}
	buf_str(&p.buf, "\x1b[?25h");
	picker_flush(&p);
	tty_restore();
	close(fd);
	tty_state.fd = -1;
	free(p.drawn);
	free(p.buf.data);
	free(keybuf.data);
	sigprocmask(SIG_SETMASK, &orig_mask, NULL);
	return rc;
}

int main(int argc, char **argv) {
	(void)argv;
	if (argc > 1 || isatty(STDIN_FILENO)) {
		fprintf(stderr, "usage: <command> | fzb\n");
		return 2;
	}
	if (!setlocale(LC_CTYPE, "") || MB_CUR_MAX == 1) {
		if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "UTF-8"))
			setlocale(LC_CTYPE, "en_US.UTF-8");
	}
	atexit(tty_restore);

	buf_t input = {0};
	if (!read_stdin_all(&input)) { free(input.data); return 2; }
	if (input.len == 0) { free(input.data); return 1; }

	item_vec_t items = {0};
	int init_cy = 0, chosen = 0;
	if (parse_items(input.data, input.len, &items, &init_cy) < 0) {
		free(items.v);
		free(input.data);
		return 1;
	}
	int rc = pick(items, init_cy, &chosen);
	if (rc == 0) {
		const item_t *it = &items.v[chosen];
		if (write_all(STDOUT_FILENO, it->val, it->val_len) < 0 ||
		    write_all(STDOUT_FILENO, "\n", 1) < 0) {
			fprintf(stderr, "fzb: write stdout: %s\n", strerror(errno));
			rc = 2;
		}
	}
	free(items.v);
	free(input.data);
	return rc;
}
