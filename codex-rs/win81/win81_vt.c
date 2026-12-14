/*
 * win81 fix 3: in-process VT/ANSI -> Win32 console API translator.
 *
 * On Windows 8.1 conhost there is no ENABLE_VIRTUAL_TERMINAL_PROCESSING.
 * codex (crossterm/ratatui) emits ANSI escape sequences. When the translator
 * is enabled, WriteConsoleW / WriteFile calls on console output handles made
 * by this exe are intercepted (import-table hook), the escape sequences are
 * parsed and executed with classic console APIs that exist on Windows 8.1:
 * SetConsoleCursorPosition, SetConsoleTextAttribute, FillConsoleOutput*,
 * ScrollConsoleScreenBuffer, Read/WriteConsoleOutputW, SetConsoleCursorInfo,
 * SetConsoleTitleW.  Plain text goes to the real WriteConsoleW.
 *
 * Supported: CUP/HVP CUU CUD CUF CUB CNL CPL CHA HPA VPA, ED, EL, ECH,
 * ICH, DCH, IL, DL, SU, SD, DECSTBM, RI/IND/NEL, DECSC/DECRC, CSI s/u,
 * SGR (16/256/RGB colours mapped to the 16 console colours, bold, reverse,
 * conceal), DECTCEM (?25), alternate screen (?47/?1047/?1049, emulated by
 * saving/restoring the visible window), OSC 0/2 title.  Everything else
 * (bracketed paste, focus, mouse, kitty keyboard, sync output, DECRQM,
 * OSC colour queries, hyperlinks...) is consumed silently.
 * Autowrap is emulated with VT "pending wrap" semantics so writing the last
 * column never scrolls the console.
 */

typedef BOOL (WINAPI *WriteConsoleW_t)(HANDLE, const VOID *, DWORD, LPDWORD, LPVOID);
typedef BOOL (WINAPI *WriteFile_t)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
static WriteConsoleW_t real_WriteConsoleW;
static WriteFile_t real_WriteFile;
static CRITICAL_SECTION vt_lock;
static int vt_enabled;

enum { ST_GROUND, ST_ESC, ST_ESC_INTER, ST_CSI, ST_OSC, ST_OSC_ESC, ST_STR, ST_STR_ESC };

#define VT_MAXP 32
static struct {
    int state;
    int params[VT_MAXP];
    int nparams;
    int have_digit;
    wchar_t priv;     /* '?', '>', '<', '=' or 0 */
    wchar_t inter;    /* intermediate byte (' ', '$', '!', ...) or 0 */
    wchar_t osc[512];
    int osclen;
    WORD default_attr;
    int fg, bg;       /* -1 = default, else 0..15 console colour index */
    int bold, reverse, conceal;
    int top, bottom;  /* scroll region, 0-based viewport rows; -1 = full */
    int pending_wrap;
    COORD saved;      /* DECSC, viewport-relative */
    int saved_valid;
    CHAR_INFO *alt_save;
    COORD alt_size;
    COORD alt_cursor;
    SMALL_RECT alt_rect;
    int alt_active;
    unsigned char u8pend[4];
    int u8len;
    wchar_t text[1024];
    int textlen;
    HANDLE h;         /* handle being written in the current call */
} vt;

/* ---------- colours ---------- */
static const unsigned char pal16[16][3] = {
    {0,0,0},{128,0,0},{0,128,0},{128,128,0},{0,0,128},{128,0,128},{0,128,128},{192,192,192},
    {128,128,128},{255,0,0},{0,255,0},{255,255,0},{0,0,255},{255,0,255},{0,255,255},{255,255,255}};

/* ANSI colour index (0..15) -> console colour bits (B=1 G=2 R=4 I=8) */
static int ansi2con(int i) {
    int c = ((i & 1) ? 4 : 0) | ((i & 2) ? 2 : 0) | ((i & 4) ? 1 : 0);
    return c | (i >= 8 ? 8 : 0);
}

static int nearest16(int r, int g, int b) {
    int best = 0; long bestd = 0x7fffffff;
    for (int i = 0; i < 16; i++) {
        long dr = r - pal16[i][0], dg = g - pal16[i][1], db = b - pal16[i][2];
        long d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (d < bestd) { bestd = d; best = i; }
    }
    return ansi2con(best);
}

static int idx256(int n) {
    if (n < 0) n = 0;
    if (n < 16) return ansi2con(n);
    if (n < 232) {
        static const int lv[6] = {0, 95, 135, 175, 215, 255};
        n -= 16;
        return nearest16(lv[n / 36], lv[(n / 6) % 6], lv[n % 6]);
    }
    if (n > 255) n = 255;
    int g = 8 + (n - 232) * 10;
    return nearest16(g, g, g);
}

static WORD cur_attr(void) {
    int fg = vt.fg < 0 ? (vt.default_attr & 0x0F) : vt.fg;
    int bg = vt.bg < 0 ? ((vt.default_attr >> 4) & 0x0F) : vt.bg;
    if (vt.bold && fg < 8) fg |= 8;
    if (vt.reverse) { int t = fg; fg = bg; bg = t; }
    if (vt.conceal) fg = bg;
    return (WORD)((vt.default_attr & 0xFF00) | (bg << 4) | fg);
}

static void apply_attr(void) { SetConsoleTextAttribute(vt.h, cur_attr()); }

/* ---------- geometry helpers ---------- */
static int info(CONSOLE_SCREEN_BUFFER_INFO *i) { return GetConsoleScreenBufferInfo(vt.h, i) != 0; }

static void set_cursor_abs(CONSOLE_SCREEN_BUFFER_INFO *i, int x, int y) {
    if (x < 0) x = 0;
    if (x >= i->dwSize.X) x = i->dwSize.X - 1;
    if (y < 0) y = 0;
    if (y >= i->dwSize.Y) y = i->dwSize.Y - 1;
    COORD c = {(SHORT)x, (SHORT)y};
    SetConsoleCursorPosition(vt.h, c);
    vt.pending_wrap = 0;
}

/* viewport-relative move, rows clamped to the window */
static void move_vp(int col, int row) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!info(&i)) return;
    int h = i.srWindow.Bottom - i.srWindow.Top + 1;
    int w = i.srWindow.Right - i.srWindow.Left + 1;
    if (row < 0) row = 0;
    if (row >= h) row = h - 1;
    if (col < 0) col = 0;
    if (col >= w) col = w - 1;
    set_cursor_abs(&i, i.srWindow.Left + col, i.srWindow.Top + row);
}

static void region_abs(CONSOLE_SCREEN_BUFFER_INFO *i, int *t, int *b) {
    int h = i->srWindow.Bottom - i->srWindow.Top + 1;
    int top = vt.top < 0 ? 0 : vt.top;
    int bot = vt.bottom < 0 ? h - 1 : vt.bottom;
    if (bot >= h) bot = h - 1;
    if (top > bot) { top = 0; bot = h - 1; }
    *t = i->srWindow.Top + top;
    *b = i->srWindow.Top + bot;
}

static void fill(CONSOLE_SCREEN_BUFFER_INFO *i, int x, int y, DWORD n) {
    if (n == 0 || y < 0 || y >= i->dwSize.Y) return;
    COORD c = {(SHORT)x, (SHORT)y};
    DWORD done;
    FillConsoleOutputCharacterW(vt.h, L' ', n, c, &done);
    FillConsoleOutputAttribute(vt.h, cur_attr(), n, c, &done);
}

/* scroll rows [t,b] (absolute) by n: n>0 up, n<0 down; columns [l,r] */
static void scroll_rows(int t, int b, int n, int l, int r) {
    if (t > b || n == 0) return;
    int rows = b - t + 1;
    CHAR_INFO blank;
    blank.Char.UnicodeChar = L' ';
    blank.Attributes = cur_attr();
    SMALL_RECT clip = {(SHORT)l, (SHORT)t, (SHORT)r, (SHORT)b};
    if (n >= rows || -n >= rows) {
        CONSOLE_SCREEN_BUFFER_INFO i;
        if (!info(&i)) return;
        for (int y = t; y <= b; y++) fill(&i, l, y, (DWORD)(r - l + 1));
        return;
    }
    SMALL_RECT src;
    COORD dst;
    if (n > 0) { src.Left = l; src.Right = r; src.Top = t + n; src.Bottom = b; dst.X = l; dst.Y = t; }
    else { src.Left = l; src.Right = r; src.Top = t; src.Bottom = b + n; dst.X = l; dst.Y = t - n; }
    ScrollConsoleScreenBufferW(vt.h, &src, &clip, dst, &blank);
}

static void linefeed(void) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!info(&i)) return;
    int t, b;
    region_abs(&i, &t, &b);
    int y = i.dwCursorPosition.Y, x = i.dwCursorPosition.X;
    int full = (vt.top < 0 || vt.top == 0) && (vt.bottom < 0 || b == i.srWindow.Bottom);
    if (y == b) {
        if (full && b == i.srWindow.Bottom) {
            if (b + 1 < i.dwSize.Y) {
                /* move the window down one line, like a terminal scrolling into scrollback */
                SMALL_RECT w = i.srWindow;
                w.Top++; w.Bottom++;
                SetConsoleWindowInfo(vt.h, TRUE, &w);
                set_cursor_abs(&i, x, y + 1);
                if (info(&i)) fill(&i, 0, y + 1, i.dwSize.X);
            } else {
                scroll_rows(0, i.dwSize.Y - 1, 1, 0, i.dwSize.X - 1);
                set_cursor_abs(&i, x, y);
            }
        } else {
            scroll_rows(t, b, 1, 0, i.dwSize.X - 1);
            set_cursor_abs(&i, x, y);
        }
    } else if (y < i.srWindow.Bottom) {
        set_cursor_abs(&i, x, y + 1);
    } else {
        vt.pending_wrap = 0;
    }
}

static void reverse_index(void) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!info(&i)) return;
    int t, b;
    region_abs(&i, &t, &b);
    int y = i.dwCursorPosition.Y;
    if (y == t) scroll_rows(t, b, -1, 0, i.dwSize.X - 1);
    else if (y > i.srWindow.Top) set_cursor_abs(&i, i.dwCursorPosition.X, y - 1);
    vt.pending_wrap = 0;
}

/* ---------- text output ---------- */
#ifndef COMMON_LVB_LEADING_BYTE
#define COMMON_LVB_LEADING_BYTE 0x0100
#endif
#ifndef COMMON_LVB_TRAILING_BYTE
#define COMMON_LVB_TRAILING_BYTE 0x0200
#endif

/*
 * win81 fix 4: how many console cells a wide (CJK) character really takes.
 * A Windows 8.1 conhost in a DBCS code page (936/932/949/950) gives it two
 * cells; in other code pages (437, 65001, ...) the legacy console gives it
 * only one.  The TUI lays text out assuming two, so measure it once at start
 * (see probe_wide) and, when it is one, pad each wide character with a space
 * so the following columns stay aligned.  CODEX_WIN81_WIDE=1/2 overrides.
 */
static int vt_wide = 2;

static int cell_width(wchar_t c) {
    if (c < 0x0300) return 1;
    /* combining marks / ZWJ / variation selectors share the previous cell */
    if ((c >= 0x0300 && c <= 0x036F) || (c >= 0x20D0 && c <= 0x20FF) ||
        (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xFE20 && c <= 0xFE2F) || c == 0x200D)
        return 0;
    if (c < 0x1100) return 1;
    if ((c <= 0x115F) || (c >= 0x2E80 && c <= 0xA4CF && c != 0x303F) || (c >= 0xAC00 && c <= 0xD7A3) ||
        (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) || (c >= 0xFF00 && c <= 0xFF60) ||
        (c >= 0xFFE0 && c <= 0xFFE6))
        return vt_wide;
    if (c >= 0xDC00 && c <= 0xDFFF) return 0; /* low surrogate: counted with the high one */
    return 1;
}

/*
 * win81 fix 4: a wide (CJK) character occupies a leading cell plus a
 * trailing cell in the console buffer; the trailing cell holds a copy of
 * the same character and is only recognised as "second half" via the
 * COMMON_LVB_LEADING_BYTE / COMMON_LVB_TRAILING_BYTE attribute bits.
 * If those bits are missing or stale, hosts that render from the buffer
 * (ConEmu, and plain conhost after attribute fills) draw the character
 * twice ("出出错错").  After writing a run that contains wide characters,
 * read the attributes back and force the leading/trailing bits to match
 * the run, so the trailing copy can never be rendered as a second glyph.
 */
static void repair_wide_attrs(const wchar_t *s, int k, int x, int y, int cells) {
    int has_wide = 0;
    for (int q = 0; q < k; q++)
        if (cell_width(s[q]) == 2) { has_wide = 1; break; }
    if (!has_wide || cells <= 0 || cells > 1024) return;
    WORD attrs[1024];
    DWORD done = 0;
    COORD c = {(SHORT)x, (SHORT)y};
    if (!ReadConsoleOutputAttribute(vt.h, attrs, (DWORD)cells, c, &done) || done == 0) return;
    int off = 0;
    for (int q = 0; q < k && off < (int)done; q++) {
        int cw = cell_width(s[q]);
        if (cw == 0) continue; /* combining / low surrogate: same cell */
        attrs[off] &= (WORD)~(COMMON_LVB_LEADING_BYTE | COMMON_LVB_TRAILING_BYTE);
        if (cw == 2) {
            attrs[off] |= COMMON_LVB_LEADING_BYTE;
            if (off + 1 < (int)done) {
                attrs[off + 1] &= (WORD)~(COMMON_LVB_LEADING_BYTE | COMMON_LVB_TRAILING_BYTE);
                attrs[off + 1] |= COMMON_LVB_TRAILING_BYTE;
            }
        }
        off += cw;
    }
    WriteConsoleOutputAttribute(vt.h, attrs, done, c, &done);
}

static void put_run(const wchar_t *s, int n) {
    DWORD done;
    while (n > 0) {
        CONSOLE_SCREEN_BUFFER_INFO i;
        if (!info(&i)) { real_WriteConsoleW(vt.h, s, n, &done, NULL); return; }
        if (vt.pending_wrap) {
            vt.pending_wrap = 0;
            set_cursor_abs(&i, i.srWindow.Left, i.dwCursorPosition.Y);
            linefeed();
            if (!info(&i)) return;
        }
        int width = i.srWindow.Right + 1; /* columns available in the window */
        if (width > i.dwSize.X) width = i.dwSize.X;
        int x = i.dwCursorPosition.X;
        int room = width - x;
        if (room <= 0) room = 1;
        /* take as many chars as fit strictly before the last column */
        int k = 0, cells = 0;
        while (k < n) {
            int cw = cell_width(s[k]);
            if (cells + cw >= room) break;
            cells += cw;
            k++;
        }
        if (k > 0) {
            int start_x = x, start_y = i.dwCursorPosition.Y;
            real_WriteConsoleW(vt.h, s, k, &done, NULL);
            repair_wide_attrs(s, k, start_x, start_y, cells);
            s += k; n -= k;
            continue;
        }
        /* next char lands on (or past) the last column: write it without moving the cursor */
        int take = (n > 1 && s[0] >= 0xD800 && s[0] <= 0xDBFF) ? 2 : 1;
        int cw = cell_width(s[0]);
        if (cw == 2 && room < 2 && x > 0) { vt.pending_wrap = 1; continue; }
        COORD c = {(SHORT)x, i.dwCursorPosition.Y};
        DWORD w;
        WORD attr[2] = {cur_attr(), cur_attr()};
        if (cw > 1) { /* mark leading/trailing cells, else the char draws twice */
            attr[0] |= COMMON_LVB_LEADING_BYTE;
            attr[1] |= COMMON_LVB_TRAILING_BYTE;
        }
        WriteConsoleOutputCharacterW(vt.h, s, take, c, &w);
        WriteConsoleOutputAttribute(vt.h, attr, cw > 1 ? 2 : 1, c, &w);
        COORD last = {(SHORT)(width - 1), i.dwCursorPosition.Y};
        SetConsoleCursorPosition(vt.h, last);
        vt.pending_wrap = 1;
        s += take; n -= take;
    }
}

static int is_wide_char(wchar_t c) {
    int saved = vt_wide, r;
    vt_wide = 2;
    r = cell_width(c) == 2;
    vt_wide = saved;
    return r;
}

static void flush_text(void) {
    if (!vt.textlen) return;
    if (vt_wide == 1) {
        /* console draws CJK in one cell: add a space after each wide char so
           the columns after it land where the TUI expects them */
        wchar_t buf[512];
        int b = 0;
        for (int q = 0; q < vt.textlen; q++) {
            if (b > (int)(sizeof buf / sizeof buf[0]) - 2) { put_run(buf, b); b = 0; }
            buf[b++] = vt.text[q];
            if (is_wide_char(vt.text[q])) buf[b++] = L' ';
        }
        if (b) put_run(buf, b);
    } else {
        put_run(vt.text, vt.textlen);
    }
    vt.textlen = 0;
}

/* ---------- alternate screen ---------- */
static void alt_enter(void) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (vt.alt_active || !info(&i)) return;
    SMALL_RECT r = i.srWindow;
    r.Left = 0; r.Right = i.dwSize.X - 1;
    COORD sz = {(SHORT)(r.Right - r.Left + 1), (SHORT)(r.Bottom - r.Top + 1)};
    CHAR_INFO *buf = (CHAR_INFO *)HeapAlloc(GetProcessHeap(), 0, sizeof(CHAR_INFO) * sz.X * sz.Y);
    if (!buf) return;
    COORD z = {0, 0};
    SMALL_RECT rr = r;
    if (!ReadConsoleOutputW(vt.h, buf, sz, z, &rr)) { HeapFree(GetProcessHeap(), 0, buf); return; }
    vt.alt_save = buf; vt.alt_size = sz; vt.alt_rect = r; vt.alt_cursor = i.dwCursorPosition;
    vt.alt_active = 1;
    for (int y = r.Top; y <= r.Bottom; y++) fill(&i, 0, y, i.dwSize.X);
    set_cursor_abs(&i, i.srWindow.Left, i.srWindow.Top);
}

static void alt_leave(void) {
    if (!vt.alt_active) return;
    COORD z = {0, 0};
    SMALL_RECT rr = vt.alt_rect;
    WriteConsoleOutputW(vt.h, vt.alt_save, vt.alt_size, z, &rr);
    SetConsoleCursorPosition(vt.h, vt.alt_cursor);
    HeapFree(GetProcessHeap(), 0, vt.alt_save);
    vt.alt_save = NULL;
    vt.alt_active = 0;
    vt.pending_wrap = 0;
}

/* ---------- SGR ---------- */
static void sgr(void) {
    if (vt.nparams == 0) { vt.nparams = 1; vt.params[0] = 0; }
    for (int k = 0; k < vt.nparams; k++) {
        int p = vt.params[k];
        if (p < 0) p = 0;
        if (p == 0) { vt.fg = vt.bg = -1; vt.bold = vt.reverse = vt.conceal = 0; }
        else if (p == 1) vt.bold = 1;
        else if (p == 22) vt.bold = 0;
        else if (p == 7) vt.reverse = 1;
        else if (p == 27) vt.reverse = 0;
        else if (p == 8) vt.conceal = 1;
        else if (p == 28) vt.conceal = 0;
        else if (p >= 30 && p <= 37) vt.fg = ansi2con(p - 30);
        else if (p == 39) vt.fg = -1;
        else if (p >= 40 && p <= 47) vt.bg = ansi2con(p - 40);
        else if (p == 49) vt.bg = -1;
        else if (p >= 90 && p <= 97) vt.fg = ansi2con(p - 90 + 8);
        else if (p >= 100 && p <= 107) vt.bg = ansi2con(p - 100 + 8);
        else if (p == 38 || p == 48 || p == 58) {
            int col = -1;
            if (k + 1 < vt.nparams && vt.params[k + 1] == 5 && k + 2 < vt.nparams) {
                col = idx256(vt.params[k + 2]); k += 2;
            } else if (k + 1 < vt.nparams && vt.params[k + 1] == 2 && k + 4 < vt.nparams) {
                col = nearest16(vt.params[k + 2], vt.params[k + 3], vt.params[k + 4]); k += 4;
            }
            if (col >= 0) { if (p == 38) vt.fg = col; else if (p == 48) vt.bg = col; }
        }
        /* 2 dim, 3 italic, 4 underline, 5 blink, 9 strike, 53 overline...: no console equivalent */
    }
    apply_attr();
}

static int P(int k, int def) {
    if (k >= vt.nparams || vt.params[k] <= 0) return def;
    return vt.params[k];
}

static void decset(int on) {
    for (int k = 0; k < (vt.nparams ? vt.nparams : 1); k++) {
        int p = vt.nparams ? vt.params[k] : 0;
        if (p == 25) {
            CONSOLE_CURSOR_INFO ci;
            if (GetConsoleCursorInfo(vt.h, &ci)) { ci.bVisible = on ? TRUE : FALSE; SetConsoleCursorInfo(vt.h, &ci); }
        } else if (p == 1049 || p == 1047 || p == 47) {
            if (on) alt_enter(); else alt_leave();
        }
        /* everything else (1, 7, 12, 1000-1006, 1004, 1007, 2004, 2026, 9001, ...) ignored */
    }
}

static void csi_dispatch(wchar_t f) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (vt.inter) {
        /* DECSCUSR (" q"), DECRQM ("$p"), DECSTR ("!p")...: ignore */
        if (vt.inter == '!' && f == 'p') { vt.fg = vt.bg = -1; vt.bold = vt.reverse = vt.conceal = 0; vt.top = vt.bottom = -1; apply_attr(); }
        return;
    }
    if (vt.priv == '?') {
        if (f == 'h') decset(1);
        else if (f == 'l') decset(0);
        return;
    }
    if (vt.priv) return; /* CSI > ... / CSI < ... / CSI = ... (kitty keyboard, XTVERSION...): ignore */
    if (!info(&i)) return;
    int vx = i.dwCursorPosition.X - i.srWindow.Left;
    int vy = i.dwCursorPosition.Y - i.srWindow.Top;
    int h = i.srWindow.Bottom - i.srWindow.Top + 1;
    int W = i.dwSize.X;
    switch (f) {
    case 'H': case 'f': move_vp(P(1, 1) - 1, P(0, 1) - 1); break;
    case 'A': move_vp(vx, vy - P(0, 1)); break;
    case 'B': case 'e': move_vp(vx, vy + P(0, 1)); break;
    case 'C': case 'a': move_vp(vx + P(0, 1), vy); break;
    case 'D': move_vp(vx - P(0, 1), vy); break;
    case 'E': move_vp(0, vy + P(0, 1)); break;
    case 'F': move_vp(0, vy - P(0, 1)); break;
    case 'G': case '`': move_vp(P(0, 1) - 1, vy); break;
    case 'd': move_vp(vx, P(0, 1) - 1); break;
    case 'J': {
        int mode = vt.nparams ? vt.params[0] : 0;
        int top = i.srWindow.Top, bot = i.srWindow.Bottom, y = i.dwCursorPosition.Y, x = i.dwCursorPosition.X;
        if (mode <= 0) {
            fill(&i, x, y, (DWORD)(W - x));
            for (int r = y + 1; r <= bot; r++) fill(&i, 0, r, W);
        } else if (mode == 1) {
            for (int r = top; r < y; r++) fill(&i, 0, r, W);
            fill(&i, 0, y, (DWORD)(x + 1));
        } else {
            for (int r = top; r <= bot; r++) fill(&i, 0, r, W);
        }
        vt.pending_wrap = 0;
        break;
    }
    case 'K': {
        int mode = vt.nparams ? vt.params[0] : 0;
        int y = i.dwCursorPosition.Y, x = i.dwCursorPosition.X;
        if (mode <= 0) fill(&i, x, y, (DWORD)(W - x));
        else if (mode == 1) fill(&i, 0, y, (DWORD)(x + 1));
        else fill(&i, 0, y, W);
        vt.pending_wrap = 0;
        break;
    }
    case 'X': fill(&i, i.dwCursorPosition.X, i.dwCursorPosition.Y, (DWORD)P(0, 1)); break;
    case '@': case 'P': {
        int n = P(0, 1), y = i.dwCursorPosition.Y, x = i.dwCursorPosition.X;
        CHAR_INFO blank; blank.Char.UnicodeChar = L' '; blank.Attributes = cur_attr();
        SMALL_RECT clip = {(SHORT)x, (SHORT)y, (SHORT)(W - 1), (SHORT)y};
        SMALL_RECT src; COORD dst;
        if (f == '@') { src.Left = x; src.Right = W - 1 - n; dst.X = x + n; }
        else { src.Left = x + n; src.Right = W - 1; dst.X = x; }
        src.Top = src.Bottom = y; dst.Y = y;
        if (src.Left <= src.Right) ScrollConsoleScreenBufferW(vt.h, &src, &clip, dst, &blank);
        else fill(&i, x, y, (DWORD)(W - x));
        break;
    }
    case 'L': case 'M': {
        int t, b;
        region_abs(&i, &t, &b);
        int y = i.dwCursorPosition.Y;
        if (y >= t && y <= b) scroll_rows(y, b, f == 'L' ? -P(0, 1) : P(0, 1), 0, W - 1);
        set_cursor_abs(&i, i.srWindow.Left, y);
        break;
    }
    case 'S': case 'T': {
        int t, b;
        region_abs(&i, &t, &b);
        scroll_rows(t, b, f == 'S' ? P(0, 1) : -P(0, 1), 0, W - 1);
        break;
    }
    case 'r': {
        int top = P(0, 1), bot = P(1, h);
        if (top < bot && bot <= h) { vt.top = top - 1; vt.bottom = bot - 1; }
        else { vt.top = vt.bottom = -1; }
        if (top == 1 && bot >= h) vt.top = vt.bottom = -1;
        move_vp(0, 0);
        break;
    }
    case 'm': sgr(); break;
    case 's': vt.saved.X = (SHORT)vx; vt.saved.Y = (SHORT)vy; vt.saved_valid = 1; break;
    case 'u': if (vt.saved_valid) move_vp(vt.saved.X, vt.saved.Y); break;
    default: break; /* n (DSR), c (DA), t (window ops), q, ... ignored */
    }
}

static void esc_dispatch(wchar_t f) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    switch (f) {
    case 'M': reverse_index(); break;
    case 'D': linefeed(); break;
    case 'E': if (info(&i)) set_cursor_abs(&i, i.srWindow.Left, i.dwCursorPosition.Y); linefeed(); break;
    case '7':
        if (info(&i)) { vt.saved.X = i.dwCursorPosition.X - i.srWindow.Left; vt.saved.Y = i.dwCursorPosition.Y - i.srWindow.Top; vt.saved_valid = 1; }
        break;
    case '8': if (vt.saved_valid) move_vp(vt.saved.X, vt.saved.Y); break;
    case 'c': vt.fg = vt.bg = -1; vt.bold = vt.reverse = vt.conceal = 0; vt.top = vt.bottom = -1; apply_attr(); break;
    default: break; /* '=', '>', ... */
    }
}

static void osc_dispatch(void) {
    vt.osc[vt.osclen] = 0;
    if ((vt.osc[0] == L'0' || vt.osc[0] == L'2') && vt.osc[1] == L';') SetConsoleTitleW(vt.osc + 2);
}

static void feed(const wchar_t *s, DWORD n) {
    for (DWORD k = 0; k < n; k++) {
        wchar_t c = s[k];
        switch (vt.state) {
        case ST_GROUND:
            if (c == 0x1B) { flush_text(); vt.state = ST_ESC; }
            else if (c == L'\n' || c == 0x0B || c == 0x0C) { flush_text(); linefeed(); }
            else if (c == L'\r') {
                CONSOLE_SCREEN_BUFFER_INFO i;
                flush_text();
                if (info(&i)) set_cursor_abs(&i, i.srWindow.Left, i.dwCursorPosition.Y);
            } else if (c == 0x08) {
                CONSOLE_SCREEN_BUFFER_INFO i;
                flush_text();
                if (info(&i) && i.dwCursorPosition.X > 0) set_cursor_abs(&i, i.dwCursorPosition.X - (vt.pending_wrap ? 0 : 1), i.dwCursorPosition.Y);
            } else if (c == L'\t') {
                CONSOLE_SCREEN_BUFFER_INFO i;
                flush_text();
                if (info(&i)) {
                    int x = (i.dwCursorPosition.X / 8 + 1) * 8;
                    if (x > i.srWindow.Right) x = i.srWindow.Right;
                    set_cursor_abs(&i, x, i.dwCursorPosition.Y);
                }
            } else if (c == 0x07 || c < 0x20 || c == 0x7F) { /* BEL & other C0: drop */ }
            else {
                vt.text[vt.textlen++] = c;
                if (vt.textlen >= (int)(sizeof(vt.text) / sizeof(vt.text[0])) - 2) flush_text();
            }
            break;
        case ST_ESC:
            if (c == L'[') { vt.state = ST_CSI; vt.nparams = 0; vt.have_digit = 0; vt.priv = 0; vt.inter = 0; vt.params[0] = -1; }
            else if (c == L']') { vt.state = ST_OSC; vt.osclen = 0; }
            else if (c == L'P' || c == L'X' || c == L'^' || c == L'_') vt.state = ST_STR;
            else if (c >= 0x20 && c <= 0x2F) vt.state = ST_ESC_INTER;
            else { esc_dispatch(c); vt.state = ST_GROUND; }
            break;
        case ST_ESC_INTER:
            if (c >= 0x30) vt.state = ST_GROUND; /* charset designation etc. */
            break;
        case ST_CSI:
            if (c >= L'0' && c <= L'9') {
                if (vt.nparams == 0) { vt.nparams = 1; vt.params[0] = 0; }
                if (vt.params[vt.nparams - 1] < 0) vt.params[vt.nparams - 1] = 0;
                if (vt.params[vt.nparams - 1] < 100000) vt.params[vt.nparams - 1] = vt.params[vt.nparams - 1] * 10 + (c - L'0');
            } else if (c == L';' || c == L':') {
                if (vt.nparams == 0) { vt.nparams = 1; vt.params[0] = -1; }
                if (vt.nparams < VT_MAXP) vt.params[vt.nparams++] = -1;
            } else if (c == L'?' || c == L'>' || c == L'<' || c == L'=') {
                vt.priv = c;
            } else if (c >= 0x20 && c <= 0x2F) {
                vt.inter = c;
            } else if (c >= 0x40 && c <= 0x7E) {
                for (int q = 0; q < vt.nparams; q++) if (vt.params[q] < 0) vt.params[q] = 0;
                /* keep "no parameter" distinguishable for P(): 0 means default */
                csi_dispatch(c);
                vt.state = ST_GROUND;
            } else if (c == 0x1B) {
                vt.state = ST_ESC;
            }
            break;
        case ST_OSC:
            if (c == 0x07) { osc_dispatch(); vt.state = ST_GROUND; }
            else if (c == 0x1B) vt.state = ST_OSC_ESC;
            else if (vt.osclen < (int)(sizeof(vt.osc) / sizeof(vt.osc[0])) - 1) vt.osc[vt.osclen++] = c;
            break;
        case ST_OSC_ESC:
            osc_dispatch();
            vt.state = ST_GROUND;
            if (c != L'\\') { k--; } /* reprocess */
            break;
        case ST_STR:
            if (c == 0x1B) vt.state = ST_STR_ESC; else if (c == 0x07) vt.state = ST_GROUND;
            break;
        case ST_STR_ESC:
            vt.state = (c == L'\\') ? ST_GROUND : ST_STR;
            break;
        }
    }
    flush_text();
}

static int is_console_out(HANDLE h) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    return h && h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &i);
}

static BOOL WINAPI hook_WriteConsoleW(HANDLE h, const VOID *buf, DWORD n, LPDWORD written, LPVOID res) {
    if (!vt_enabled || !is_console_out(h)) return real_WriteConsoleW(h, buf, n, written, res);
    EnterCriticalSection(&vt_lock);
    vt.h = h;
    feed((const wchar_t *)buf, n);
    LeaveCriticalSection(&vt_lock);
    if (written) *written = n;
    return TRUE;
}

static BOOL WINAPI hook_WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD written, LPOVERLAPPED ov) {
    if (!vt_enabled || ov || !is_console_out(h)) return real_WriteFile(h, buf, n, written, ov);
    EnterCriticalSection(&vt_lock);
    vt.h = h;
    const unsigned char *p = (const unsigned char *)buf;
    DWORD left = n;
    while (left > 0) {
        unsigned char tmp[4096 + 4];
        int t = 0;
        for (int q = 0; q < vt.u8len; q++) tmp[t++] = vt.u8pend[q];
        vt.u8len = 0;
        DWORD chunk = left > 4096 ? 4096 : left;
        memcpy(tmp + t, p, chunk);
        t += chunk; p += chunk; left -= chunk;
        /* keep an incomplete trailing UTF-8 sequence for the next call */
        int cut = t, back = 0;
        while (back < 3 && cut - back - 1 >= 0 && (tmp[cut - back - 1] & 0xC0) == 0x80) back++;
        if (cut - back - 1 >= 0) {
            unsigned char lead = tmp[cut - back - 1];
            int need = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : (lead >= 0xC0) ? 2 : 1;
            if (need > back + 1) { cut = cut - back - 1; }
        }
        for (int q = cut; q < t && vt.u8len < 4; q++) vt.u8pend[vt.u8len++] = tmp[q];
        wchar_t wbuf[4100];
        int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)tmp, cut, wbuf, 4100);
        if (wn > 0) feed(wbuf, (DWORD)wn);
    }
    LeaveCriticalSection(&vt_lock);
    if (written) *written = n;
    return TRUE;
}

/* Measure the cell width of U+4E2D on this console, then erase the probe. */
static int probe_wide(HANDLE out) {
    char v[8];
    DWORD n = GetEnvironmentVariableA("CODEX_WIN81_WIDE", v, sizeof v);
    if (n == 1 && (v[0] == '1' || v[0] == '2')) return v[0] - '0';
    CONSOLE_SCREEN_BUFFER_INFO i, j;
    if (!GetConsoleScreenBufferInfo(out, &i)) return 2;
    COORD at = i.dwCursorPosition;
    if (i.dwSize.X - at.X < 4) { at.X = 0; }
    if (i.dwSize.X < 4) return 2;
    WCHAR keep_ch[2] = {L' ', L' '};
    WORD keep_attr[2] = {i.wAttributes, i.wAttributes};
    DWORD d;
    ReadConsoleOutputCharacterW(out, keep_ch, 2, at, &d);
    ReadConsoleOutputAttribute(out, keep_attr, 2, at, &d);
    SetConsoleCursorPosition(out, at);
    int w = 2;
    if (real_WriteConsoleW(out, L"\x4E2D", 1, &d, NULL) && GetConsoleScreenBufferInfo(out, &j) &&
        j.dwCursorPosition.Y == at.Y) {
        int dx = j.dwCursorPosition.X - at.X;
        if (dx == 1) w = 1;
    }
    WriteConsoleOutputCharacterW(out, keep_ch, 2, at, &d);
    WriteConsoleOutputAttribute(out, keep_attr, 2, at, &d);
    SetConsoleCursorPosition(out, i.dwCursorPosition);
    return w;
}

int win81_vt_wide_cells(void) { return vt_wide; }

/* returns 1 if the translator was enabled */
int win81_vt_translator_init(void) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!out || out == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(out, &i)) return 0;
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    real_WriteConsoleW = (WriteConsoleW_t)GetProcAddress(k32, "WriteConsoleW");
    real_WriteFile = (WriteFile_t)GetProcAddress(k32, "WriteFile");
    if (!real_WriteConsoleW || !real_WriteFile) return 0;
    vt_wide = probe_wide(out);
    InitializeCriticalSection(&vt_lock);
    vt.default_attr = i.wAttributes;
    vt.fg = vt.bg = -1;
    vt.top = vt.bottom = -1;
    vt.state = ST_GROUND;
    vt_enabled = 1;
    patch_iat("WriteConsoleW", (void *)hook_WriteConsoleW);
    patch_iat("WriteFile", (void *)hook_WriteFile);
    return 1;
}

/* called at exit / on fatal error: leave alt screen, reset colours & cursor */
void win81_vt_translator_reset(void) {
    if (!vt_enabled) return;
    EnterCriticalSection(&vt_lock);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    vt.h = out;
    if (vt.alt_active) alt_leave();
    SetConsoleTextAttribute(out, vt.default_attr);
    CONSOLE_CURSOR_INFO ci;
    if (GetConsoleCursorInfo(out, &ci)) { ci.bVisible = TRUE; SetConsoleCursorInfo(out, &ci); }
    vt.fg = vt.bg = -1; vt.bold = vt.reverse = vt.conceal = 0; vt.top = vt.bottom = -1;
    LeaveCriticalSection(&vt_lock);
}
