/*
 * =============================================================================
 * fzb — minimal single-file terminal line picker (a self-documenting C tour)
 * =============================================================================
 *
 * Draws an inline picker below your shell prompt on /dev/tty and prints the
 * chosen value to stdout. Zero CLI flags, zero external dependencies.
 *
 * Optional NUL framing lets a producer separate what fzb prints from what it
 * draws (for example, `git for-each-ref --format='%(refname:short)%00...'`):
 *
 *   text              displays "text", prints "text"
 *   val\0disp         displays "disp", prints "val"
 *   val\0\0disp       same, and starts the cursor on this line
 *   \0disp            dim, non-selectable header row (skipped by navigation)
 *
 * -----------------------------------------------------------------------------
 * ARCHITECTURE AT A GLANCE
 * -----------------------------------------------------------------------------
 *
 *   stdin pipe ──► [ flat byte buffer ] ──► item_t slices (zero-copy)
 *                                                  │
 *   /dev/tty   ◄── [ reusable frame buf ] ◄── [ differential renderer ]
 *        │                                         ▲
 *        └── raw keypresses ──► [ ESC decoder ] ───┘
 *                                     │ (Enter)
 *                                     ▼
 *                                stdout pipe (chosen val + '\n')
 *
 * -----------------------------------------------------------------------------
 * WHY IT IS FAST (and why comments don't slow it down)
 * -----------------------------------------------------------------------------
 * The C preprocessor strips comments during translation, so this prose adds no
 * executable instructions and zero runtime cost. The speed comes from five
 * concrete techniques you will see below:
 *
 *   1. Zero-copy arena parsing (§4): All of stdin is read into one contiguous
 *      buffer. Each item stores two (pointer, length) slices into that buffer —
 *      no per-line malloc() and no string copying.
 *   2. Geometric 2x buffer growth (§2, §4): Buffers double in capacity when
 *      full, keeping appends O(1) amortized instead of risking O(N^2) copies.
 *   3. Differential row redraws (§7): Each draw scans the visible rows in
 *      O(height) and only repaints rows whose item or selection changed. Moving
 *      within the viewport repaints 2 rows; scrolling repaints all visible rows.
 *   4. Single-pass truncation with O(1) rollback (§6): Instead of pre-scanning
 *      every line's width before drawing it, we draw in one pass and bookmark
 *      the last safe ellipsis cut point. If a line overflows, we rewind
 *      `frame.len` to that bookmark.
 *   5. Frame batching & input coalescing (§7, §8): A redraw is assembled in
 *      one reusable userspace buffer (no steady-state allocations once sized)
 *      and flushed inside DEC Mode 2026 synchronized-update markers. Queued
 *      movement keys in the current read chunk are applied before painting once.
 *
 * -----------------------------------------------------------------------------
 * HOW TO READ THIS FILE (5 PASSES)
 * -----------------------------------------------------------------------------
 * C requires functions to be declared before they are called, so this file
 * builds bottom-up from primitives to main(). You don't need to read it
 * linearly — search for `[§1]`..`[§10]` (with brackets) to jump straight to
 * any section heading:
 *
 *   Pass 1 — Big picture:
 *     Read §1 (Types & Constants), then jump to §10 (main) and §9 (run_picker)
 *     to see the entire lifecycle end to end.
 *
 *   Pass 2 — C memory & zero-copy parsing:
 *     Read §2 (Memory & Dynamic Buffer) and §4 (NUL-Framed Parser).
 *     Concepts: realloc, pointer invalidation, size_t overflow guards, slices.
 *
 *   Pass 3 — Unix terminals & race-free signals:
 *     Read §2 (signal flags/handlers), §3 (POSIX I/O), §5 (/dev/tty, Raw Mode
 *     & Cursor Query), and §9 (sigprocmask + pselect).
 *     Concepts: termios, volatile sig_atomic_t, atomic signal unblocking.
 *
 *   Pass 4 — Fast rendering & terminal text handling:
 *     Read §6 (ANSI SGR, UTF-8/wcwidth & Rollback Truncation) and §7
 *     (Differential Renderer & Viewport Management).
 *     Concepts: CSI escape codes, bytes vs columns, DEC 2026 sync updates.
 *
 *   Pass 5 — Keyboard input state machine:
 *     Read §8 (Navigation & Terminal Key Decoder).
 *     Concepts: Ctrl bitmask (& 0x1f), ESC ambiguity timeout, lookup tables.
 *
 * -----------------------------------------------------------------------------
 * SECTION INDEX (search with brackets, e.g. "[§7]", to jump to the heading)
 * -----------------------------------------------------------------------------
 *   §1   Configuration, ANSI Escape Codes & Data Structures
 *   §2   Terminal Safety Guard, Signals, Memory & Byte Buffers
 *   §3   Robust POSIX I/O Helpers
 *   §4   Zero-Copy Line Parser & NUL Framing
 *   §5   Controlling Terminal (/dev/tty), Raw Mode & Cursor Query
 *   §6   Row Rendering: ANSI Colors, UTF-8 Width & Single-Pass Truncation
 *   §7   Differential Screen Renderer & Viewport Management
 *   §8   Navigation & Terminal Key Decoder
 *   §9   Event Loop & Signal Architecture (run_picker)
 *   §10  Entry Point (main)
 */

/*
 * Feature-test macros MUST appear before any #include.
 *
 * Compiling with strict `-std=c11` hides POSIX and OS extensions from system
 * headers unless we explicitly opt in:
 *   _XOPEN_SOURCE 700  exposes POSIX.1-2008 + XSI (pselect, sigaction,
 *                      clock_gettime, wcwidth).
 *   _DEFAULT_SOURCE    exposes BSD extensions on Linux/glibc (cfmakeraw,
 *                      TIOCGWINSZ / struct winsize).
 *   _DARWIN_C_SOURCE   re-exposes those same BSD/Apple APIs on macOS, which
 *                      otherwise hides them when _XOPEN_SOURCE is defined.
 */
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700

#include <errno.h>       /* errno, EINTR */
#include <fcntl.h>       /* open(), O_RDWR, O_CLOEXEC */
#include <limits.h>      /* INT_MAX */
#include <locale.h>      /* setlocale(), LC_CTYPE (needed for multibyte wcwidth) */
#include <signal.h>      /* sigaction(), sigprocmask(), SIGWINCH, SIGINT... */
#include <stdarg.h>      /* va_list, va_start, va_end (variadic buf_fmt) */
#include <stdbool.h>     /* bool, true, false */
#include <stdint.h>      /* uint8_t, int64_t, SIZE_MAX */
#include <stdio.h>       /* fprintf(), vsnprintf(), stderr */
#include <stdlib.h>      /* realloc(), free(), exit(), atexit(), MB_CUR_MAX */
#include <string.h>      /* memcpy(), memmove(), memchr(), memcmp(), strlen() */
#include <sys/ioctl.h>   /* ioctl(), TIOCGWINSZ, struct winsize */
#include <sys/select.h>  /* pselect(), fd_set, FD_ZERO, FD_SET, FD_SETSIZE */
#include <termios.h>     /* struct termios, tcgetattr(), tcsetattr(), cfmakeraw */
#include <time.h>        /* clock_gettime(), CLOCK_MONOTONIC, struct timespec */
#include <unistd.h>      /* read(), write(), close(), isatty(), STDIN_FILENO */
#include <wchar.h>       /* wchar_t, mbstate_t, mbrtowc(), wcwidth() */


/* =============================================================================
 * [§1] Configuration, ANSI Escape Codes & Data Structures
 * =============================================================================
 * Start here on Pass 1. Every compile-time constant, ANSI escape sequence,
 * and struct used in the program lives in this section.
 */

/*
 * [C idiom] Why an `enum` instead of `#define` or `static const int`?
 * In C11 (unlike C++), a `const int` is not an integer constant expression, so
 * it cannot be used in `switch` case labels or file-scope fixed array bounds
 * (even though block-scope VLAs may use one). Meanwhile `#define` performs
 * preprocessor token substitution without C scope or type checking. Unnamed
 * `enum` values give you real, scoped integer constant expressions.
 */
enum {
	ESC_DELAY_MS   = 100, /* Wait window to tell lone Esc from an arrow key */
	CPR_TIMEOUT_MS = 500, /* Max wait for terminal cursor-position reply */
	TAB_STOP       = 8,   /* Standard terminal tab width in columns */
	SCROLL_CONTEXT = 3,   /* Keep up to 3 lines visible above/below cursor */
	GUTTER_WIDTH   = 2,   /* Leading "* " or "  " columns on every row */
	ELLIPSIS_WIDTH = 2,   /* Truncation marker "··" takes 2 columns */
	DEFAULT_ROWS   = 24,  /* Fallback terminal height if ioctl fails */
	DEFAULT_COLS   = 80,  /* Fallback terminal width if ioctl fails */

	/* Process exit codes (matching fzf / Unix shell conventions): */
	EXIT_OK        = 0,   /* User pressed Enter to pick a line */
	EXIT_EMPTY     = 1,   /* Empty input or no selectable items */
	EXIT_ERROR     = 2,   /* Bad usage, I/O failure, or out of memory */
	EXIT_ABORT     = 130, /* Cancelled (Esc/q/Ctrl-C/signal = 128 + SIGINT) */
};

/*
 * [C idiom] Compile-time element count for a fixed-size array.
 * C arrays decay to raw pointers when passed to functions and don't store
 * their own length, so `sizeof(arr) / sizeof(arr[0])` only works on the actual
 * array variable (like ESC_KEYS in §8).
 */
#define ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

/*
 * [ASCII / C idiom] Control key bitmask.
 * In ASCII, Ctrl+A..Ctrl+Z produce bytes 1..26 — literally the letter's lower
 * 5 bits. Masking with 0x1f (binary 0001_1111) clears the upper 3 bits:
 *   'c' = 0x63 (0110_0011)  -->  CTRL_KEY('c') = 0x03 (ETX / Ctrl-C)
 *   'l' = 0x6c (0110_1100)  -->  CTRL_KEY('l') = 0x0c (FF  / Ctrl-L)
 * (Named CTRL_KEY rather than CTRL to avoid colliding with BSD/macOS headers.)
 */
#define CTRL_KEY(ch) ((ch) & 0x1f)

/*
 * ANSI SGR (Select Graphic Rendition) escape sequences.
 *
 * Syntax: `\x1b[` (CSI — Control Sequence Introducer) + semicolon-separated
 * numeric parameters + `m`.
 *
 * Notice the leading semicolon in `"\x1b[;1;32m"`: an empty parameter before
 * `;` means `0` (reset all attributes). So `"\x1b[;1;32m"` means "reset
 * everything first, then bold (1) + green foreground (32)", guaranteeing prior
 * styling (such as dim or background color) can never bleed across cells.
 *
 * [C detail] `static` at file scope means "private to this .c file" (internal
 * linkage). Declaring `const char NAME[]` as an array instead of a `const char
 * *` pointer stores the bytes directly with no separate pointer object and
 * makes the byte length available at compile time via `sizeof(NAME) - 1`.
 */
static const char SGR_RESET[]    = "\x1b[0m";    /* Reset all text attributes */
static const char SGR_POINTER[]  = "\x1b[;1;32m";/* Reset + bold + green ('*') */
static const char SGR_CURRENT[]  = "\x1b[;32m";  /* Reset + green (selected) */
static const char SGR_NORMAL[]   = "\x1b[;37m";  /* Reset + light gray/white */
static const char SGR_HEADER[]   = "\x1b[;2;37m";/* Reset + dim + white */
static const char SGR_FG_GREEN[] = "\x1b[32m";   /* Foreground green only */
static const char SGR_FG_WHITE[] = "\x1b[37m";   /* Foreground white only */
static const char SYM_CR_DIM[]   = "\x1b[2m"     /* Dim attribute + UTF-8 U+240D */
                                   "\xe2\x90\x8d";/* SYMBOL FOR CR: '␍' */

/*
 * Terminal control sequences (non-color CSI / DEC Private Mode commands).
 *
 * [C detail] Adjacent string literals separated only by whitespace/comments
 * are concatenated at compile time into one contiguous byte array.
 */
static const char TERM_SHOW_CURSOR[]  = "\x1b[?25h"; /* DECTCEM: show cursor */
static const char TERM_ERASE_BELOW[]  = "\x1b[J";    /* ED0: clear to screen end */
static const char TERM_ERASE_EOL[]    = "\x1b[K";    /* EL0: clear to line end */
static const char TERM_NEXT_LINE[]    = "\n\x1b[G";  /* Newline + column 1 */
static const char TERM_CPR_QUERY[]    = "\x1b[?25l"  /* DECTCEM: hide cursor first... */
                                        "\x1b[6n";   /* ...then ask row;col (DSR) */
static const char FRAME_PREFIX[]      = "\x1b[?2026h"/* Sync update ON (request batch) */
                                        "\x1b[?7l"   /* Auto-wrap OFF (no wrap scroll) */
                                        "\x1b[?25l"; /* Keep cursor hidden */
static const char FRAME_SUFFIX[]      = "\x1b[?7h"   /* Auto-wrap ON (restore) */
                                        "\x1b[?2026l";/* Sync update OFF (present frame) */

/*
 * Growable byte buffer (like Go's `[]byte` or `bytes.Buffer`).
 * Used for three things: reading all of stdin, buffering /dev/tty keypresses,
 * and assembling each rendered screen frame before flushing.
 */
typedef struct {
	char  *data; /* Heap-allocated byte array (NULL until first append) */
	size_t len;  /* Number of valid bytes currently stored */
	size_t cap;  /* Allocated capacity in bytes (>= len) */
} buf_t;

/*
 * One parsed input line — represented as two zero-copy slices into stdin_buf.
 *
 * [C contrast] Standard C strings are NUL-terminated (`char *` ending in '\0').
 * While you can borrow a suffix by advancing a pointer, taking an arbitrary
 * bounded substring (ending before the original '\0') requires copying or
 * mutating the buffer, and embedded NUL bytes terminate the string early.
 * Pairing a `const char *` with an explicit `size_t` length avoids both limits.
 */
typedef struct {
	const char *val;       /* Slice printed to stdout when picked */
	size_t      val_len;
	const char *disp;      /* Slice rendered on /dev/tty */
	size_t      disp_len;
	bool        is_header; /* True for "\0display" rows (dim, not selectable) */
} item_t;

/* Growable array of parsed items (like Go's `[]item_t`). */
typedef struct {
	item_t *data;
	size_t  len;
	size_t  cap;
} item_vec_t;

/* Snapshot of what was last painted onto one visible screen row (for diffing). */
typedef struct {
	int  item_index; /* Which item from items.data[] is on this screen row */
	bool is_current; /* Whether it was drawn with the green "* " highlight */
} row_state_t;

/*
 * Complete runtime state for the inline picker.
 *
 * Notice the distinction between two vertical coordinates:
 *   - `cursor` / `scroll_top` are indices into `items.data[]` (0 .. items.len-1).
 *   - `term_row` is the terminal's physical cursor row inside our viewport
 *     (0 .. height-1), tracked in software so we can emit fast relative jumps.
 */
typedef struct {
	int          tty_fd;     /* Open file descriptor for /dev/tty */
	int          cursor;     /* Index in items[] of the highlighted item */
	int          scroll_top; /* Index in items[] displayed on screen row 0 */
	int          max_height; /* Initial viewport height (ceiling on resize) */
	int          height;     /* Current visible height in terminal rows */
	int          width;      /* Current terminal width in columns */
	int          start_col;  /* 0-based column where prompt left cursor */
	int          term_row;   /* Physical cursor row inside picker (0..height-1) */
	bool         started;    /* True once screen rows have been claimed */
	item_vec_t   items;      /* All parsed items (zero-copy slices) */
	row_state_t *drawn;      /* Diff cache: what is currently on each row */
	size_t       drawn_len;  /* Number of entries allocated in drawn[] */
	buf_t        frame;      /* Reusable output buffer for the next paint */
} picker_t;

/* Abstract user commands, decoupled from raw terminal bytes and keybindings. */
typedef enum {
	ACT_NONE = 0,
	ACT_UP,
	ACT_DOWN,
	ACT_PAGE_UP,
	ACT_PAGE_DOWN,
	ACT_TOP,
	ACT_BOTTOM,
	ACT_ACCEPT,
	ACT_ABORT,
	ACT_REDRAW,
} action_t;


/* =============================================================================
 * [§2] Terminal Safety Guard, Signals, Memory & Byte Buffers
 * =============================================================================
 * Low-level building blocks shared by the rest of the program.
 */

/*
 * File-scope terminal state used to restore cooked mode on exit or OOM.
 * Why global? `atexit(tty_restore)` accepts a `void (*)(void)` callback with
 * no context argument, and `die_oom()` tries to restore the terminal before
 * printing an error and exiting so the user's shell isn't left in raw mode.
 */
static struct {
	int            fd;
	struct termios orig;
	bool           raw_active;
} tty_state = { .fd = -1 };

/*
 * Flags set by signal handlers when the OS kernel delivers a signal.
 *
 * [C / POSIX idiom] Why `volatile sig_atomic_t`?
 *   1. `sig_atomic_t` is the integer type C guarantees can be accessed as an
 *      atomic entity even when an asynchronous signal interrupts execution.
 *   2. `volatile` prevents the compiler from hoisting or eliminating loads and
 *      stores of these flags across loop iterations (note: `volatile` is for
 *      signal handlers and memory-mapped I/O, not multithreaded synchronization).
 *   3. Signal handlers ONLY flip these flags — calling malloc(), fprintf(), or
 *      other non-async-signal-safe functions inside a handler is undefined
 *      behavior and can deadlock if the signal arrived while malloc() held a
 *      lock.
 */
static volatile sig_atomic_t got_winch = 0; /* Terminal window resized */
static volatile sig_atomic_t got_quit  = 0; /* SIGINT/SIGTERM/SIGHUP/SIGQUIT */

/* `(void)sig;` silences `-Wunused-parameter` because POSIX dictates the signature. */
static void on_sigwinch(int sig) { (void)sig; got_winch = 1; }
static void on_sigquit(int sig)  { (void)sig; got_quit  = 1; }

/* Best-effort restore of the user's original terminal settings (idempotent). */
static void tty_restore(void) {
	if (tty_state.raw_active && tty_state.fd >= 0) {
		tcsetattr(tty_state.fd, TCSANOW, &tty_state.orig);
		tty_state.raw_active = false;
	}
}

/*
 * Abort cleanly on out-of-memory or size overflow.
 *
 * [C11 keyword] `_Noreturn` tells the compiler and reader that this function
 * never returns to its caller. Note that on OOM we restore cooked termios
 * settings (best-effort) before printing to stderr, though we do not attempt
 * to write escape sequences to re-show the cursor.
 */
static _Noreturn void die_oom(void) {
	tty_restore();
	fprintf(stderr, "fzb: out of memory\n");
	exit(EXIT_ERROR);
}

/*
 * Checked `realloc` wrapper: aborts cleanly on allocation failure.
 *
 * [C gotcha] `realloc(ptr, 0)` has implementation-defined behavior across OSes
 * (it may return NULL on success or free `ptr`). Passing `size ? size : 1`
 * guarantees a valid non-NULL pointer or a genuine out-of-memory failure.
 */
static void *xrealloc(void *ptr, size_t size) {
	void *p = realloc(ptr, size ? size : 1);
	if (!p) die_oom();
	return p;
}

/*
 * Append `n` raw bytes to `b`, growing geometrically when capacity is exceeded.
 *
 * [Performance] Starting at 4096 bytes (a common initial chunk — 4 KiB page on
 * x86_64, 16 KiB on Apple Silicon) and doubling capacity gives amortized O(1)
 * cost per byte appended. Growing by a fixed increment can degrade to O(N^2)
 * copying whenever `realloc()` cannot extend the block in place.
 *
 * [C safety] `size_t` is unsigned, so `b->len + n` would silently wrap around
 * on overflow. Checking `n > SIZE_MAX - b->len` first is the standard
 * overflow-safe way to test `b->len + n > SIZE_MAX` in C.
 */
static void buf_add(buf_t *b, const void *src, size_t n) {
	if (n == 0) return;
	if (n > SIZE_MAX - b->len) die_oom();

	size_t need = b->len + n;
	if (need > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < need)
			cap = (cap <= SIZE_MAX / 2) ? cap * 2 : need;
		b->data = xrealloc(b->data, cap);
		b->cap = cap;
	}
	memcpy(b->data + b->len, src, n);
	b->len += n;
}

static void buf_str(buf_t *b, const char *s) {
	buf_add(b, s, strlen(s));
}

/*
 * Format a short string (like `\x1b[12A`) into a small stack buffer (`tmp`),
 * then append it to `b`. Formatting itself uses no heap memory (`buf_add` may
 * still grow `b` if needed).
 */
static void buf_fmt(buf_t *b, const char *fmt, ...) {
	char tmp[64];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n > 0 && (size_t)n < sizeof(tmp))
		buf_add(b, tmp, (size_t)n);
}

static int clamp_int(int v, int lo, int hi) {
	return v < lo ? lo : (v > hi ? hi : v);
}

/*
 * Monotonic timestamp in milliseconds.
 * CLOCK_MONOTONIC only ever ticks forward — unlike wall-clock time, it never
 * jumps backward if NTP adjusts your system clock during a timeout wait.
 */
static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Return the byte length of the next multibyte character in `s` under the
 * active LC_CTYPE locale (UTF-8 when available). Falls back to 1 byte on NUL,
 * invalid, or incomplete sequences so callers always make forward progress.
 */
static size_t mb_char_len(const uint8_t *s, size_t len) {
	mbstate_t st = {0};
	size_t n = mbrtowc(NULL, (const char *)s, len, &st);
	return (n == 0 || n == (size_t)-1 || n == (size_t)-2) ? 1 : n;
}


/* =============================================================================
 * [§3] Robust POSIX I/O Helpers
 * =============================================================================
 * Raw kernel syscalls (`read`, `write`) are minimal and fast, but POSIX allows
 * them to transfer fewer bytes than requested ("short writes") or return -1
 * with `errno == EINTR` when a signal arrives mid-call. These wrappers handle
 * both so callers never have to think about partial syscalls.
 */

/* Write all `len` bytes to `fd`, retrying on short writes and EINTR. */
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

/*
 * Slurp all of STDIN_FILENO into a single contiguous buffer in 8 KiB chunks.
 *
 * [Performance] Why read into one flat buffer instead of line-by-line helpers
 * like `getline()` (which does handle embedded NULs)?
 * Owning one contiguous backing buffer lets §4 slice every line in place with
 * zero per-line heap allocations, zero string copies, and strong cache locality.
 */
static bool read_stdin_all(buf_t *out) {
	char tmp[8192];
	for (;;) {
		ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
		if (n < 0) {
			if (errno == EINTR) continue;
			fprintf(stderr, "fzb: read stdin: %s\n", strerror(errno));
			return false;
		}
		if (n == 0) return true; /* EOF: upstream command closed the pipe */
		buf_add(out, tmp, (size_t)n);
	}
}


/* =============================================================================
 * [§4] Zero-Copy Line Parser & NUL Framing
 * =============================================================================
 * Splits the flat `stdin` buffer into an array of `item_t` slices:
 *
 *   stdin_buf:  "main\0\0* main\nfeat\0feat (1h)\n\0Remote\n"
 *                ^       ^       ^     ^            ^
 *   items[0]:    val     disp    |     |            |  (init_cursor = 0)
 *   items[1]:                    val   disp         |
 *   items[2]:                                       disp (is_header = true)
 *
 * [Crucial C lifetime & pointer-invalidation rule]
 * Every `item_t` holds raw pointers directly into `stdin_buf.data`. That is
 * only safe because:
 *   1. `read_stdin_all()` finishes BEFORE `parse_items()` creates any slices.
 *      If `stdin_buf` ever called `realloc()` afterward, the allocator could
 *      move the buffer to a new address, turning every slice into a dangling
 *      pointer (use-after-free).
 *   2. `stdin_buf` stays alive until `main()` finishes printing the chosen val.
 */

/* Parse one line slice (without its '\n') and append it to `list`. */
static void push_item(item_vec_t *list, const char *line, size_t len, int *init_cursor) {
	/* Keep item indices within `int` range (INT_MAX items would exceed 80 GB). */
	if (list->len >= (size_t)INT_MAX) die_oom();
	if (list->len == list->cap) {
		size_t next = list->cap ? list->cap * 2 : 64;
		if (next > SIZE_MAX / sizeof(item_t)) die_oom();
		list->data = xrealloc(list->data, next * sizeof(item_t));
		list->cap = next;
	}

	/* Default case: plain "text" — value and display are the same slice. */
	item_t it = {
		.val       = line,
		.val_len   = len,
		.disp      = line,
		.disp_len  = len,
		.is_header = false,
	};

	/*
	 * Scan for the first NUL separator using `memchr` (not `strchr`, since
	 * `line` is bounded by `len`, not NUL-terminated; optimized libc builds
	 * often vectorize `memchr` with SIMD instructions).
	 */
	const char *nul = (len > 0) ? memchr(line, '\0', len) : NULL;
	if (nul == line) {
		/* "\0display" -> non-selectable dim header row */
		it.val_len   = 0;
		it.disp      = line + 1;
		it.disp_len  = len - 1;
		it.is_header = true;
	} else if (nul) {
		size_t vlen = (size_t)(nul - line);
		it.val_len = vlen;
		if (vlen + 1 < len && nul[1] == '\0') {
			/* "val\0\0display" -> separate display + initial cursor marker */
			it.disp     = nul + 2;
			it.disp_len = len - vlen - 2;
			if (*init_cursor < 0) *init_cursor = (int)list->len;
		} else {
			/* "val\0display" -> separate display, default cursor */
			it.disp     = nul + 1;
			it.disp_len = len - vlen - 1;
		}
	}

	list->data[list->len++] = it;
}

/*
 * Parse all lines from `data[0..len)` into `list`.
 * Sets `*init_cursor` to the first `val\0\0disp` line, or else the first
 * selectable (non-header) line. Returns 0 on success, or -1 if every line is a
 * header (nothing selectable).
 */
static int parse_items(const char *data, size_t len, item_vec_t *list, int *init_cursor) {
	/* Match fzf: strip at most one trailing '\n' so "a\nb\n" yields 2 items. */
	if (len > 0 && data[len - 1] == '\n') len--;

	*init_cursor = -1;
	for (size_t pos = 0;;) {
		const char *nl = (pos < len) ? memchr(data + pos, '\n', len - pos) : NULL;
		size_t line_len = nl ? (size_t)(nl - (data + pos)) : (len - pos);
		push_item(list, data + pos, line_len, init_cursor);
		if (!nl) break;
		pos = (size_t)(nl - data) + 1;
	}

	/* Ensure at least one selectable item exists and pick a default cursor. */
	for (size_t i = 0; i < list->len; i++) {
		if (!list->data[i].is_header) {
			if (*init_cursor < 0) *init_cursor = (int)i;
			return 0;
		}
	}
	return -1;
}


/* =============================================================================
 * [§5] Controlling Terminal (/dev/tty), Raw Mode & Cursor Query
 * =============================================================================
 * Because `fzb` runs inside pipelines (`git branch | fzb`) and command
 * substitutions (`b=$(git branch | fzb)`), stdin is redirected and stdout may
 * be too. Opening `/dev/tty` directly keeps all interactive drawing and
 * keypress reads completely independent of stdin and stdout.
 */

/*
 * Switch `/dev/tty` from normal "cooked" mode into "raw" mode.
 *
 * In cooked mode, the OS terminal driver buffers input until Enter, echoes
 * every character to the screen, translates '\r' to '\n', and turns Ctrl-C
 * into SIGINT. `cfmakeraw()` disables all of those so we receive every byte
 * immediately as it is pressed. `VMIN = 1, VTIME = 0` tells `read()` to block
 * until at least 1 byte is available.
 */
static bool tty_enter_raw(int fd) {
	if (tcgetattr(fd, &tty_state.orig) < 0) {
		fprintf(stderr, "fzb: /dev/tty: %s\n", strerror(errno));
		return false;
	}
	struct termios raw = tty_state.orig;
	cfmakeraw(&raw);
	raw.c_cc[VMIN]  = 1;
	raw.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &raw) < 0) {
		fprintf(stderr, "fzb: /dev/tty: %s\n", strerror(errno));
		return false;
	}
	tty_state.raw_active = true;
	return true;
}

/* Query current terminal dimensions via ioctl, falling back to 24x80. */
static void tty_size(int fd, int *rows, int *cols) {
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
		*rows = ws.ws_row;
		*cols = ws.ws_col;
		return;
	}
	*rows = DEFAULT_ROWS;
	*cols = DEFAULT_COLS;
}

/*
 * Wait up to `timeout_ms` for at least 1 byte to become readable on `fd`.
 *
 * [macOS portability quirk] On macOS (Darwin), `poll()` on `/dev/tty` returns
 * POLLNVAL and cannot monitor the controlling terminal device, whereas
 * `select()` / `pselect()` works reliably on both macOS and Linux.
 */
static bool tty_wait_readable(int fd, int timeout_ms) {
	if (fd < 0 || fd >= FD_SETSIZE) return false;
	int64_t deadline = now_ms() + timeout_ms;
	for (;;) {
		int64_t rem = deadline - now_ms();
		if (rem < 0) rem = 0;
		struct timespec ts = {
			.tv_sec  = (time_t)(rem / 1000),
			.tv_nsec = (long)((rem % 1000) * 1000000L),
		};
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		int n = pselect(fd + 1, &rfds, NULL, NULL, &ts, NULL);
		if (n < 0 && errno == EINTR) continue;
		return n > 0 && FD_ISSET(fd, &rfds);
	}
}

/* Read one chunk of raw bytes from `/dev/tty` and append it to `b`. */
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

/*
 * Scan `typed` for a Cursor Position Report reply (`\x1b[<row>;<col>R`).
 *
 * Why splice it out of `typed` instead of discarding the whole buffer?
 * If the user pressed `j` or `Enter` before `fzb` finished starting
 * ("typeahead"), those keystrokes arrive on the same `/dev/tty` stream right
 * before or after the terminal's `\x1b[row;colR` reply! Removing ONLY the CPR
 * bytes with `memmove()` (safe for overlapping memory, unlike `memcpy`) keeps
 * all typeahead keystrokes intact for the main event loop.
 */
static bool parse_cpr_column(buf_t *typed, int *col_out) {
	for (size_t i = 0; i + 4 < typed->len; i++) {
		if (typed->data[i] != '\x1b' || typed->data[i + 1] != '[') continue;

		size_t k = i + 2;
		/* Skip 1-based row digits */
		if (typed->data[k] < '0' || typed->data[k] > '9') continue;
		while (k < typed->len && typed->data[k] >= '0' && typed->data[k] <= '9') k++;
		if (k >= typed->len || typed->data[k] != ';') continue;

		/* Parse 1-based column digits */
		if (++k >= typed->len || typed->data[k] < '0' || typed->data[k] > '9') continue;
		long col = 0;
		while (k < typed->len && typed->data[k] >= '0' && typed->data[k] <= '9') {
			if (col < 1000000) col = col * 10 + (typed->data[k] - '0');
			k++;
		}

		if (k < typed->len && typed->data[k] == 'R') {
			/* Found `\x1b[row;colR`: splice it out, preserving surrounding bytes. */
			size_t end = k + 1;
			size_t tail = typed->len - end;
			if (tail > 0) memmove(typed->data + i, typed->data + end, tail);
			typed->len -= (end - i);
			*col_out = (col > 0) ? (int)(col - 1) : 0; /* Convert 1-based -> 0-based */
			return true;
		}
	}
	return false;
}

/*
 * Ask the terminal which 0-based column the cursor is currently sitting on.
 * If the prompt left the cursor mid-line (col > 0), picker_start() drops down
 * a row so we don't overwrite the prompt, and cleanup restores it on exit.
 */
static int tty_query_cursor_col(int fd, buf_t *typed) {
	if (write_all(fd, TERM_CPR_QUERY, sizeof(TERM_CPR_QUERY) - 1) < 0)
		return 0;

	int64_t deadline = now_ms() + CPR_TIMEOUT_MS;
	for (;;) {
		int64_t rem = deadline - now_ms();
		if (rem <= 0 || !tty_wait_readable(fd, (int)rem)) break;
		if (tty_read_chunk(fd, typed) < 0) break;

		int col = 0;
		if (parse_cpr_column(typed, &col))
			return col;
	}
	return 0;
}


/* =============================================================================
 * [§6] Row Rendering: ANSI Colors, UTF-8 Width & Single-Pass Truncation
 * =============================================================================
 * Turns one `item_t` into terminal bytes inside `p->frame`. Three subtle
 * problems happen together on every row:
 *   1. Preserving ANSI SGR color sequences from tools like `git --color=always`
 *      without letting a line's `\x1b[0m` reset wipe out `fzb`'s green current-
 *      row style, while neutralizing other escape sequences by dropping their
 *      leading ESC byte (e.g., `ESC[2Jfoo` displays harmlessly as `[2Jfoo`).
 *   2. Best-effort column accounting: bytes, Unicode code points, grapheme
 *      clusters, and terminal cells are four different units. We use the active
 *      locale's `mbrtowc()` + `wcwidth()` to estimate per-character column
 *      widths (0 for combining marks, 1 for Latin, 2 for wide CJK/emoji; tabs
 *      expand to the next multiple of 8). Complex grapheme clusters (such as
 *      ZWJ emoji sequences or variation selectors) can still differ by terminal.
 *   3. Truncating overlong lines with `··` in one pass without pre-scanning.
 */

/*
 * Forward an ANSI SGR sequence (`\x1b[...m`) from item text into `b`,
 * rewriting resets so they return to the row's base style (`base_sgr`) rather
 * than wiping out our green current-line or dim header color:
 *
 *   \x1b[m or \x1b[0m   -->  base_sgr
 *   \x1b[39m            -->  fg_restore (green if current, else white)
 *   \x1b[0;1;33m        -->  base_sgr + \x1b[1;33m
 *   everything else     -->  passed through verbatim (256-color, RGB, dim, ...)
 */
static void emit_sgr_sequence(buf_t *b, const char *seq, size_t len,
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

/*
 * Check if `s[0..len)` begins with restricted SGR syntax (`\x1b[` + digits,
 * `;`, or `:` subparameter separators + `m`). Validates syntax only, not
 * individual SGR parameter semantics. Returns full byte length, or 0.
 */
static size_t try_parse_sgr(const char *s, size_t len) {
	if (len < 3 || s[0] != 0x1b || s[1] != '[') return 0;
	size_t k = 2;
	while (k < len && ((s[k] >= '0' && s[k] <= '9') || s[k] == ';' || s[k] == ':'))
		k++;
	return (k < len && s[k] == 'm') ? (k + 1) : 0;
}

/*
 * Best-effort column width of one wide character (0, 1, or 2 cells) using the
 * active locale's `wcwidth()` table. When `wcwidth()` returns -1 (unknown /
 * newer code point), we use a pragmatic heuristic: treat `>= U+1F000` (which
 * covers most modern emoji blocks, though also some non-emoji symbols) as
 * width 2, and everything else as width 1.
 */
static int codepoint_width(wchar_t wc) {
	int gw = wcwidth(wc);
	if (gw < 0) gw = (wc >= 0x1f000) ? 2 : 1;
	return gw;
}

/* Draw the 2-column left gutter: bold green "* " for current row, "  " else. */
static void write_row_gutter(buf_t *out, bool is_current, const char *base_sgr) {
	if (is_current) {
		buf_str(out, SGR_POINTER);
		buf_str(out, "*");
		buf_str(out, SGR_NORMAL);
		buf_str(out, " ");
		buf_str(out, SGR_CURRENT);
	} else {
		buf_str(out, SGR_RESET);
		buf_str(out, "  ");
		buf_str(out, base_sgr);
	}
}

/*
 * Render one item row into `p->frame`, clipping cleanly at `p->width` columns.
 *
 * [Performance: single-pass speculative rendering with O(1) rollback]
 * Suppose we have `limit = 5` columns and ellipsis width `ew = 2` (`··`):
 *   - Safe prefix width if we have to truncate is `limit - ew = 3`.
 *   - As we render `"123456"` character-by-character into `p->frame`:
 *       '1','2','3' -> width 3 (<= 3, no bookmark yet)
 *       '4'         -> 3 + 1 > 3! Save `cut_buf_len = frame.len` & `cut_width = 3`.
 *                      Still <= 5, so keep going and emit '4'.
 *       '5'         -> width 5 (<= 5, emit '5'). If the string ended here,
 *                      we painted `"12345"` in ONE pass without measuring first!
 *       '6'         -> 5 + 1 > 5! Jump to `truncate:`, rewind `frame.len =
 *                      cut_buf_len` in O(1), append `"··"` -> `"123··"`.
 */
static void render_row(picker_t *p, row_state_t row) {
	const item_t *it         = &p->items.data[row.item_index];
	const char   *base_sgr   = row.is_current ? SGR_CURRENT
	                         : (it->is_header ? SGR_HEADER : SGR_NORMAL);
	const char   *fg_restore = row.is_current ? SGR_FG_GREEN : SGR_FG_WHITE;

	write_row_gutter(&p->frame, row.is_current, base_sgr);

	int limit = p->width - GUTTER_WIDTH;
	if (limit <= 0) {
		buf_str(&p->frame, SGR_RESET);
		return;
	}

	int ew = (limit < ELLIPSIS_WIDTH) ? limit : ELLIPSIS_WIDTH;
	int col_w = 0;                /* Display columns emitted so far */
	int cut_width = 0;            /* Display columns at the rollback bookmark */
	size_t cut_buf_len = SIZE_MAX;/* Sentinel: SIZE_MAX means not bookmarked yet */

	const char *s = it->disp;
	size_t slen = it->disp_len;

	for (size_t pos = 0; pos < slen;) {
		unsigned char ch = (unsigned char)s[pos];

		/* 1. Escape sequences: allow SGR colors, neutralize everything else. */
		if (ch == 0x1b) {
			size_t sgr_len = try_parse_sgr(s + pos, slen - pos);
			if (sgr_len > 0) {
				emit_sgr_sequence(&p->frame, s + pos, sgr_len, base_sgr, fg_restore);
				pos += sgr_len;
			} else {
				/* Drop the raw ESC byte so non-SGR sequences render as harmless text. */
				pos++;
			}
			continue;
		}

		/* 2. Tabs (expanded to spaces) and carriage returns (shown as dim '␍'). */
		if (ch == '\t' || ch == '\r') {
			int gw = (ch == '\t') ? (TAB_STOP - (col_w % TAB_STOP)) : 1;
			if (cut_buf_len == SIZE_MAX && col_w + gw > limit - ew) {
				cut_buf_len = p->frame.len;
				cut_width = col_w;
			}
			if (col_w + gw > limit) goto truncate;
			if (ch == '\t') {
				for (int i = 0; i < gw; i++) buf_add(&p->frame, " ", 1);
			} else {
				buf_str(&p->frame, SYM_CR_DIM);
				buf_str(&p->frame, base_sgr);
			}
			col_w += gw;
			pos++;
			continue;
		}

		/* 3. Regular text: decode next character under the active LC_CTYPE locale. */
		mbstate_t st = {0};
		wchar_t wc = 0;
		size_t step = mbrtowc(&wc, s + pos, slen - pos, &st);
		/* step==0 (embedded NUL), -1 (invalid byte), -2 (truncated UTF-8) */
		if (step == 0 || step == (size_t)-1 || step == (size_t)-2) {
			pos++;
			continue;
		}
		/* Drop invisible C0 (0x00..0x1f), DEL (0x7f), and C1 (0x80..0x9f) controls. */
		if (wc < 0x20 || wc == 0x7f || (wc >= 0x80 && wc <= 0x9f)) {
			pos += step;
			continue;
		}

		int gw = codepoint_width(wc);
		if (gw > 0) {
			if (cut_buf_len == SIZE_MAX && col_w + gw > limit - ew) {
				cut_buf_len = p->frame.len;
				cut_width = col_w;
			}
			if (col_w + gw > limit) goto truncate;
		}
		buf_add(&p->frame, s + pos, step);
		col_w += gw;
		pos += step;
	}

done:
	buf_str(&p->frame, SGR_RESET);
	/* Erase any leftover characters from a previously longer line on this row. */
	if (col_w < limit) buf_str(&p->frame, TERM_ERASE_EOL);
	return;

truncate:
	if (cut_buf_len != SIZE_MAX) p->frame.len = cut_buf_len;
	buf_str(&p->frame, base_sgr);
	for (int i = 0; i < ew; i++) buf_str(&p->frame, "\xc2\xb7"); /* UTF-8 '·' */
	col_w = cut_width + ew;
	goto done;
}


/* =============================================================================
 * [§7] Differential Screen Renderer & Viewport Management
 * =============================================================================
 * Keeps the inline picker fast and reduces terminal flicker:
 *   - Frame batching: every escape code and row for one frame is appended into
 *     `p->frame`, then written to `/dev/tty` bracketed by DEC Mode 2026
 *     synchronized-output markers (`\x1b[?2026h` ... `\x1b[?2026l`). Note that
 *     the flush issues three `write_all()` calls (not one atomic syscall), so
 *     Mode 2026 is a terminal-side hint: supporting terminals (Ghostty, Kitty,
 *     iTerm2, WezTerm, Alacritty) buffer and present the frame together, while
 *     older terminals safely ignore it.
 *   - Differential drawing: `p->drawn[r]` caches the `{item_index, is_current}`
 *     last written to screen row `r`. Each draw scans all visible rows in
 *     O(height). When the viewport stays put, moving by 1 line only repaints 2
 *     rows; when the viewport scrolls, every visible row's `item_index` shifts
 *     so all visible rows repaint.
 */

/* Flush the accumulated frame to `/dev/tty` and reuse the buffer's capacity. */
static void picker_flush(picker_t *p) {
	if (p->frame.len == 0) return;
	write_all(p->tty_fd, FRAME_PREFIX, sizeof(FRAME_PREFIX) - 1);
	write_all(p->tty_fd, p->frame.data, p->frame.len);
	write_all(p->tty_fd, FRAME_SUFFIX, sizeof(FRAME_SUFFIX) - 1);
	p->frame.len = 0; /* Keep capacity so steady-state frames avoid realloc */
}

/*
 * Move the terminal cursor to column 0 of viewport row `target_row`.
 *
 * Why relative `\x1b[nA` / `\x1b[nB` instead of absolute `\x1b[row;colH`?
 * Because `fzb` draws *inline* below your shell prompt (never switching to the
 * fullscreen alternate buffer). If the terminal scrolled to make room for the
 * picker, absolute screen row numbers shifted — relative movement from our
 * software-tracked `term_row` stays accurate regardless of where we sit.
 */
static void move_cursor_to_row(picker_t *p, int target_row) {
	if (target_row > p->term_row)
		buf_fmt(&p->frame, "\x1b[%dB", target_row - p->term_row);
	else if (target_row < p->term_row)
		buf_fmt(&p->frame, "\x1b[%dA", p->term_row - target_row);
	buf_add(&p->frame, "\r", 1);
	p->term_row = target_row;
}

/*
 * Adjust `p->scroll_top` so `p->cursor` stays inside the visible viewport,
 * keeping up to SCROLL_CONTEXT (3) lookahead lines above/below when possible
 * (just like Vim's `scrolloff` and `fzf`).
 */
static void update_scroll_window(picker_t *p) {
	int n = (int)p->items.len;
	int h = p->height;

	int min_off = p->cursor - h + 1;
	if (min_off < 0) min_off = 0;

	int max_off = (p->cursor < n - h) ? p->cursor : (n - h);
	if (max_off < 0) max_off = 0;

	p->scroll_top = clamp_int(p->scroll_top, min_off, max_off);

	int ctx = (h / 2 < SCROLL_CONTEXT) ? (h / 2) : SCROLL_CONTEXT;
	while (p->scroll_top > min_off &&
	       (p->cursor - p->scroll_top) < ctx &&
	       (h - (p->cursor - p->scroll_top) - 1) >= ctx)
		p->scroll_top--;
	while (p->scroll_top < max_off &&
	       (h - (p->cursor - p->scroll_top) - 1) < ctx &&
	       (p->cursor - p->scroll_top) >= ctx)
		p->scroll_top++;
}

/*
 * Queue drawing commands into `p->frame` for every visible row that changed
 * since the last frame (or every row when `force_all` is true).
 *
 * Why `{item_index, is_current}` is a complete cache key: item text is
 * immutable after startup, and any terminal resize calls `picker_redraw()`
 * which passes `force_all = true`.
 *
 * [C subtlety] `xrealloc()` leaves newly grown `drawn[]` entries uninitialized.
 * Setting `force_all = true` when resizing ensures the `||` below short-
 * circuits before reading `p->drawn[r]`, overwriting every entry cleanly.
 */
static void picker_draw(picker_t *p, bool force_all) {
	update_scroll_window(p);

	if (p->drawn_len != (size_t)p->height) {
		p->drawn = xrealloc(p->drawn, (size_t)p->height * sizeof(row_state_t));
		p->drawn_len = (size_t)p->height;
		force_all = true;
	}

	for (int r = 0; r < p->height; r++) {
		row_state_t want = {
			.item_index = p->scroll_top + r,
			.is_current = (p->scroll_top + r) == p->cursor,
		};
		if (force_all ||
		    p->drawn[r].item_index != want.item_index ||
		    p->drawn[r].is_current != want.is_current) {
			p->drawn[r] = want;
			move_cursor_to_row(p, r);
			render_row(p, want);
		}
	}
}

/*
 * Claim `p->height` inline rows below the prompt and paint the first frame.
 * Printing `height - 1` newlines scrolls the terminal as many lines as needed
 * if we started near the bottom of the window; jumping back up `height - 1`
 * rows lands on row 0 of our reserved viewport.
 */
static void picker_start(picker_t *p, int start_col) {
	p->start_col = start_col;
	if (start_col > 0) buf_str(&p->frame, TERM_NEXT_LINE);
	buf_str(&p->frame, TERM_ERASE_BELOW);
	for (int i = 0; i < p->height - 1; i++) buf_str(&p->frame, TERM_NEXT_LINE);
	if (p->height > 1) buf_fmt(&p->frame, "\x1b[%dA", p->height - 1);
	p->started = true;
	picker_draw(p, true);
	picker_flush(p);
}

/* Re-query window size and repaint everything (called on SIGWINCH or Ctrl-L). */
static void picker_redraw(picker_t *p) {
	int rows, cols;
	tty_size(p->tty_fd, &rows, &cols);
	move_cursor_to_row(p, 0);
	buf_str(&p->frame, TERM_ERASE_BELOW);
	p->height = (rows < p->max_height) ? rows : p->max_height;
	p->width  = cols;
	if (p->height > 1)
		buf_fmt(&p->frame, "\x1b[%dB\x1b[%dA", p->height - 1, p->height - 1);
	picker_draw(p, true);
	picker_flush(p);
}


/* =============================================================================
 * [§8] Navigation & Terminal Key Decoder
 * =============================================================================
 * Translates raw bytes from `/dev/tty` into `action_t` commands and moves the
 * cursor while skipping `\0display` header rows.
 *
 * Terminal keyboard encoding primer:
 *   - Plain keys send ASCII bytes ('j', 'k', 'g', 'G', 'q').
 *   - Enter commonly sends CR ('\r', 0x0d) in raw mode because `cfmakeraw()`
 *     disables CR-to-NL translation (`ICRNL`), though terminal configs can vary.
 *   - Ctrl+letter sends `letter & 0x1f` (0x01..0x1a).
 *   - Special keys (Arrows, Home, End, PgUp, PgDn) send multi-byte escape
 *     sequences: ESC (0x1b) + `[` (CSI, followed by optional parameter bytes
 *     0x30..0x3f, intermediate bytes 0x20..0x2f, and a final byte 0x40..0x7e),
 *     or ESC + `O` (SS3, an alternate introducer used in application cursor
 *     mode, parsed by the same scanner here).
 *   - Ambiguity: pressing literal `Esc` also sends a single `0x1b`. That is
 *     why `has_incomplete_escape()` + `ESC_DELAY_MS` (100 ms) waits briefly
 *     for follow-up bytes before deciding a trailing `0x1b` was a lone Esc.
 */

/* Scan from `from` in direction `dir` (+1 or -1) for the nearest selectable item. */
static int find_selectable(const picker_t *p, int from, int dir) {
	int n = (int)p->items.len;
	for (int i = from; i >= 0 && i < n; i += dir) {
		if (!p->items.data[i].is_header) return i;
	}
	return -1;
}

/* Apply a movement action to `p->cursor`, skipping non-selectable headers. */
static void picker_move(picker_t *p, action_t act) {
	int n = (int)p->items.len;
	int page = (p->height - 1 > 1) ? (p->height - 1) : 1;
	int next = -1;

	switch (act) {
	case ACT_UP:
		next = find_selectable(p, p->cursor - 1, -1);
		break;
	case ACT_DOWN:
		next = find_selectable(p, p->cursor + 1, 1);
		break;
	case ACT_TOP:
		next = find_selectable(p, 0, 1);
		/* If the first item fits on page 1, reveal any header rows above it. */
		if (next >= 0 && next < p->height) p->scroll_top = 0;
		break;
	case ACT_BOTTOM:
		next = find_selectable(p, n - 1, -1);
		break;
	case ACT_PAGE_UP: {
		/* Bound before subtracting to avoid signed integer overflow. */
		int target = (p->cursor < page) ? 0 : (p->cursor - page);
		next = find_selectable(p, target, -1);
		if (next < 0) next = find_selectable(p, target + 1, 1);
		break;
	}
	case ACT_PAGE_DOWN: {
		/* Bound before adding to avoid signed integer overflow. */
		int target = (page > n - 1 - p->cursor) ? (n - 1) : (p->cursor + page);
		next = find_selectable(p, target, 1);
		if (next < 0) next = find_selectable(p, target - 1, -1);
		break;
	}
	default:
		break;
	}

	if (next >= 0) p->cursor = next;
}

/*
 * Lookup table mapping CSI/SS3 payloads (the bytes AFTER `\x1b[` or `\x1bO`)
 * to picker actions. Covers xterm, rxvt, tmux, and macOS Terminal/iTerm/Ghostty
 * variants for Arrows, Alt+Arrows (`1;3A`, `1;9A`, `1;11A`), PgUp/Dn, Home/End.
 */
static const struct {
	const char *seq;
	action_t    act;
} ESC_KEYS[] = {
	{"A",     ACT_UP},        {"1;1A", ACT_UP},   {"1;3A",  ACT_UP},
	{"1;9A",  ACT_UP},        {"1;11A", ACT_UP},
	{"B",     ACT_DOWN},      {"1;1B", ACT_DOWN}, {"1;3B",  ACT_DOWN},
	{"1;9B",  ACT_DOWN},      {"1;11B", ACT_DOWN},
	{"5~",    ACT_PAGE_UP},   {"6~",   ACT_PAGE_DOWN},
	{"H",     ACT_TOP},       {"1~",   ACT_TOP},  {"7~",    ACT_TOP},
	{"F",     ACT_BOTTOM},    {"4~",   ACT_BOTTOM}, {"8~",  ACT_BOTTOM},
};

/*
 * Find the end offset of a CSI/SS3 escape sequence starting at `b[0] == 0x1b`,
 * `b[1] == '['` or `'O'`.
 *   Returns > 0 : total byte length of the complete sequence
 *   Returns   0 : valid prefix so far, still waiting for the final byte
 *   Returns  -1 : malformed byte (not a valid CSI sequence)
 */
static int csi_sequence_end(const uint8_t *b, size_t len) {
	bool digits_only = true;
	for (size_t i = 2; i < len; i++) {
		uint8_t c = b[i];
		/* ECMA-48 final byte (0x40..0x7e), or rxvt's '$' terminator after digits. */
		if ((c >= 0x40 && c <= 0x7e) || (c == '$' && digits_only && i > 2))
			return (int)(i + 1);
		/* Intermediate bytes (0x20..0x2f) and parameter bytes (0x30..0x3f). */
		if (c < 0x20 || c > 0x3f) return -1;
		digits_only = digits_only && (c >= '0' && c <= '9');
	}
	return 0;
}

/*
 * Return true if `b[0..len)` ends with a lone ESC or an unfinished CSI/SS3
 * sequence, signaling the event loop to wait up to ESC_DELAY_MS for more bytes.
 */
static bool has_incomplete_escape(const uint8_t *b, size_t len) {
	for (size_t i = len; i > 0; i--) {
		if (b[i - 1] == 0x1b) {
			size_t idx = i - 1;
			if (idx == len - 1) return true; /* Trailing lone 0x1b */
			return (b[idx + 1] == '[' || b[idx + 1] == 'O') &&
			       csi_sequence_end(b + idx, len - idx) == 0;
		}
	}
	return false;
}

/*
 * Decode one escape sequence starting at `b[0] == 0x1b`.
 * Writes the number of bytes consumed into `*consumed`.
 */
static action_t decode_escape_key(const uint8_t *b, size_t len, size_t *consumed) {
	size_t alt = 0;
	/* Terminals often encode Alt+<special key> by prepending an extra ESC. */
	if (len > 2 && b[1] == 0x1b) {
		b++;
		len--;
		alt = 1;
	}
	if (len == 1) {
		*consumed = 1;
		return ACT_ABORT; /* Lone Esc after timeout */
	}
	if (b[1] == 0x1b) {
		*consumed = alt + 2;
		return ACT_ABORT; /* Double-Esc */
	}
	if (b[1] != '[' && b[1] != 'O') {
		/* Alt+<normal char>: ignore the whole Alt-modified character cleanly. */
		*consumed = alt + 1 + mb_char_len(b + 1, len - 1);
		return ACT_NONE;
	}

	int end = csi_sequence_end(b, len);
	if (end <= 0) {
		*consumed = alt + 2;
		return ACT_NONE;
	}

	size_t payload_len = (size_t)(end - 2);
	for (size_t i = 0; i < ARRAY_LEN(ESC_KEYS); i++) {
		if (strlen(ESC_KEYS[i].seq) == payload_len &&
		    memcmp(b + 2, ESC_KEYS[i].seq, payload_len) == 0) {
			*consumed = alt + (size_t)end;
			return ESC_KEYS[i].act;
		}
	}

	/*
	 * Match fzf: for short unrecognized sequences (<= 4 bytes, e.g. Alt+[
	 * followed quickly by 'j' -> `\x1b[j`), consume only the `\x1b[` prefix so
	 * the trailing letter still works; swallow longer unknown sequences whole.
	 */
	*consumed = (end <= 4) ? (alt + 2) : (alt + (size_t)end);
	return ACT_NONE;
}

/* Decode the next key (1+ bytes) from `b[0..len)` into an `action_t`. */
static action_t decode_next_key(const uint8_t *b, size_t len, size_t *consumed) {
	*consumed = 1;
	switch (b[0]) {
	case 0x1b:
		return decode_escape_key(b, len, consumed);
	case 'j': case CTRL_KEY('j'): case CTRL_KEY('n'):
		return ACT_DOWN;
	case 'k': case CTRL_KEY('k'): case CTRL_KEY('p'):
		return ACT_UP;
	case 'g':
		return ACT_TOP;
	case 'G':
		return ACT_BOTTOM;
	case '\r':
		return ACT_ACCEPT;
	case 'q': case CTRL_KEY('c'): case CTRL_KEY('g'): case CTRL_KEY('q'): case CTRL_KEY('d'):
		return ACT_ABORT;
	case CTRL_KEY('l'):
		return ACT_REDRAW;
	default:
		*consumed = mb_char_len(b, len);
		return ACT_NONE;
	}
}

/*
 * Process all bytes currently in `keybuf`, then paint once at the end.
 *
 * [Performance: movement coalescing] If holding `j` delivers multiple bytes in
 * one `read()`, movement actions update `p->cursor` in memory before a single
 * final draw. `ACT_REDRAW` (Ctrl-L) repaints immediately; accept/abort return
 * early. (Any further bytes still queued in the kernel wait for the next loop.)
 *
 * Returns EXIT_OK (0) on accept, EXIT_ABORT (130) on abort, or -1 to continue.
 */
static int handle_input_bytes(picker_t *p, const uint8_t *b, size_t len) {
	while (len > 0) {
		size_t n = 0;
		action_t act = decode_next_key(b, len, &n);
		b += n;
		len -= n;
		if (act == ACT_ACCEPT) return EXIT_OK;
		if (act == ACT_ABORT)  return EXIT_ABORT;
		if (act == ACT_REDRAW) picker_redraw(p);
		else                   picker_move(p, act);
	}
	picker_draw(p, false);
	picker_flush(p);
	return -1;
}


/* =============================================================================
 * [§9] Event Loop & Signal Architecture (run_picker)
 * =============================================================================
 * This is the heart of the interactive session.
 *
 * [Unix systems classic: race-free signals with `sigprocmask` + `pselect`]
 * Naive code checks `if (got_winch)` and then calls `select()`. If a SIGWINCH
 * arrives *between* the `if` check and entering `select()`, `got_winch` flips
 * to 1, yet `select()` still sleeps until a keypress — ignoring the resize.
 *
 * Solution:
 *   1. Block SIGWINCH/SIGINT/SIGTERM/SIGHUP/SIGQUIT with `sigprocmask()`
 *      before entering the loop (saving the inherited mask in `orig_mask`).
 *   2. Pass `&orig_mask` to `pselect()`. The kernel atomically installs
 *      `orig_mask` and puts the process to sleep in one step.
 *   3. If an unblocked signal in `orig_mask` was pending (or arrives while
 *      sleeping), its handler sets our flag, `pselect()` returns EINTR, the
 *      kernel restores the blocked mask, and our loop handles the flag right
 *      away with no check-before-sleep race. (During the short timed waits in
 *      `tty_wait_readable()`, signals stay blocked until control returns here.)
 */

static void install_signal_handlers(sigset_t *orig_mask) {
	sigset_t block_set;
	sigemptyset(&block_set);
	sigaddset(&block_set, SIGINT);
	sigaddset(&block_set, SIGTERM);
	sigaddset(&block_set, SIGHUP);
	sigaddset(&block_set, SIGQUIT);
	sigaddset(&block_set, SIGWINCH);
	sigprocmask(SIG_BLOCK, &block_set, orig_mask);

	/* Keep all 5 signals masked while a handler runs to prevent re-entrancy. */
	struct sigaction sa_quit  = {0};
	struct sigaction sa_winch = {0};
	sa_quit.sa_handler  = on_sigquit;
	sa_quit.sa_mask     = block_set;
	sa_winch.sa_handler = on_sigwinch;
	sa_winch.sa_mask    = block_set;

	sigaction(SIGINT,   &sa_quit,  NULL);
	sigaction(SIGTERM,  &sa_quit,  NULL);
	sigaction(SIGHUP,   &sa_quit,  NULL);
	sigaction(SIGQUIT,  &sa_quit,  NULL);
	sigaction(SIGWINCH, &sa_winch, NULL);
}

/*
 * Run the interactive picker on `/dev/tty`.
 * On EXIT_OK (0), writes the selected item index to `*chosen_out`.
 */
static int run_picker(item_vec_t items, int init_cursor, int *chosen_out) {
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "fzb: open /dev/tty: %s\n", strerror(errno));
		return EXIT_ERROR;
	}
	tty_state.fd = fd;

	sigset_t orig_mask;
	install_signal_handlers(&orig_mask);

	if (!tty_enter_raw(fd)) {
		close(fd);
		tty_state.fd = -1;
		sigprocmask(SIG_SETMASK, &orig_mask, NULL);
		return EXIT_ERROR;
	}

	int rows, cols;
	tty_size(fd, &rows, &cols);
	int h = (items.len < (size_t)rows) ? (int)items.len : rows;

	/*
	 * [C99 idiom] Designated initializers: named fields get the given values
	 * and every omitted field (scroll_top, term_row, started, drawn, frame...)
	 * is guaranteed to be zero-initialized, just like struct literals in Go.
	 */
	picker_t p = {
		.tty_fd     = fd,
		.items      = items,
		.cursor     = init_cursor,
		.max_height = h,
		.height     = h,
		.width      = cols,
	};
	buf_t keybuf = {0};

	/* Query starting column (capturing any early typeahead into `keybuf`). */
	picker_start(&p, tty_query_cursor_col(fd, &keybuf));

	int rc = EXIT_ERROR;
	for (;;) {
		/* 1. Process any buffered keypresses (including startup typeahead). */
		if (keybuf.len > 0) {
			while (has_incomplete_escape((const uint8_t *)keybuf.data, keybuf.len) &&
			       tty_wait_readable(fd, ESC_DELAY_MS)) {
				if (tty_read_chunk(fd, &keybuf) < 0) goto cleanup;
			}
			int res = handle_input_bytes(&p, (const uint8_t *)keybuf.data, keybuf.len);
			keybuf.len = 0; /* Reuse keybuf's memory without freeing */
			if (res >= 0) {
				rc = res;
				goto cleanup;
			}
		}

		/* 2. Check signals before sleeping. */
		if (got_quit) { rc = EXIT_ABORT; goto cleanup; }
		if (got_winch) { got_winch = 0; picker_redraw(&p); continue; }

		/* 3. Sleep atomically until either a keypress or a signal arrives. */
		if (fd >= FD_SETSIZE) {
			fprintf(stderr, "fzb: /dev/tty fd exceeds FD_SETSIZE\n");
			goto cleanup;
		}
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		int n = pselect(fd + 1, &rfds, NULL, NULL, NULL, &orig_mask);
		if (n < 0 && errno != EINTR) {
			fprintf(stderr, "fzb: select /dev/tty: %s\n", strerror(errno));
			goto cleanup;
		}

		/* 4. Handle whatever woke us up. */
		if (got_quit) { rc = EXIT_ABORT; goto cleanup; }
		if (got_winch) { got_winch = 0; picker_redraw(&p); }
		if (n > 0 && FD_ISSET(fd, &rfds) && tty_read_chunk(fd, &keybuf) < 0)
			goto cleanup;
	}

/*
 * [C idiom: `goto cleanup;` single-exit teardown]
 * C doesn't have `defer` (Go) or RAII destructors (C++/Rust). Jumping to one
 * shared cleanup label at the end of a function is standard idiomatic C (used
 * heavily in the Linux kernel) to keep normal and error teardown in one place.
 * Terminal restoration is still best-effort (`tcsetattr()` errors are ignored,
 * and uncatchable signals like SIGKILL bypass cleanup).
 */
cleanup:
	*chosen_out = p.cursor;
	if (p.started) {
		move_cursor_to_row(&p, 0);
		buf_str(&p.frame, TERM_ERASE_BELOW);
		/* If we dropped down a row at startup, step back to the prompt column. */
		if (p.start_col > 0)
			buf_fmt(&p.frame, "\x1b[A\x1b[%dG", p.start_col + 1);
	}
	buf_str(&p.frame, TERM_SHOW_CURSOR);
	picker_flush(&p);

	tty_restore();
	close(fd);
	tty_state.fd = -1;
	free(p.drawn);
	free(p.frame.data);
	free(keybuf.data);
	sigprocmask(SIG_SETMASK, &orig_mask, NULL);
	return rc;
}


/* =============================================================================
 * [§10] Entry Point (main)
 * =============================================================================
 * High-level program flow:
 *   validate stdin -> enable multibyte locale -> read stdin into 1 flat buffer
 *   -> slice lines without copying -> run interactive picker on /dev/tty ->
 *   print chosen value to stdout -> free & exit.
 */

int main(int argc, char **argv) {
	(void)argv;
	if (argc > 1 || isatty(STDIN_FILENO)) {
		fprintf(stderr, "usage: <command> | fzb\n");
		return EXIT_ERROR;
	}

	/*
	 * Enable a multibyte character locale (preferring UTF-8) so `mbrtowc()`
	 * and `wcwidth()` decode multibyte input and estimate character widths.
	 *
	 * Every C program starts in the 1-byte "C" locale (MB_CUR_MAX == 1). We
	 * try the environment's locale ("") first; if that fails or stays single-
	 * byte, we try common UTF-8 locale names. Note that `MB_CUR_MAX > 1` only
	 * indicates a multibyte locale (not strictly UTF-8), and all fallbacks can
	 * fail on minimal systems.
	 */
	if (!setlocale(LC_CTYPE, "") || MB_CUR_MAX == 1) {
		if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "UTF-8"))
			setlocale(LC_CTYPE, "en_US.UTF-8");
	}

	/* Safety net so `exit()` in `die_oom()` still attempts to restore the TTY. */
	atexit(tty_restore);

	buf_t stdin_buf = {0};
	if (!read_stdin_all(&stdin_buf)) {
		free(stdin_buf.data);
		return EXIT_ERROR;
	}
	if (stdin_buf.len == 0) {
		free(stdin_buf.data);
		return EXIT_EMPTY;
	}

	item_vec_t items = {0};
	int init_cursor = 0;
	int chosen = 0;
	if (parse_items(stdin_buf.data, stdin_buf.len, &items, &init_cursor) < 0) {
		free(items.data);
		free(stdin_buf.data);
		return EXIT_EMPTY;
	}

	int rc = run_picker(items, init_cursor, &chosen);
	if (rc == EXIT_OK) {
		const item_t *it = &items.data[chosen];
		if (write_all(STDOUT_FILENO, it->val, it->val_len) < 0 ||
		    write_all(STDOUT_FILENO, "\n", 1) < 0) {
			fprintf(stderr, "fzb: write stdout: %s\n", strerror(errno));
			rc = EXIT_ERROR;
		}
	}

	/* Free the item slice table first, then the backing stdin buffer. */
	free(items.data);
	free(stdin_buf.data);
	return rc;
}
