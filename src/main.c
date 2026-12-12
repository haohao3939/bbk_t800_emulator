#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include "mips32.h"
#include "jz4740.h"
#include "jit_x64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOAD_VADDR 0x80004000u
#define LOAD_POFF  0x00004000u

static FILE *g_log_latest = NULL;

static void init_logs(void) {
    g_log_latest = fopen("emu.log", "wb");
    const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
    if (g_log_latest) fwrite(bom, 1, 3, g_log_latest);
}

static void flush_logs(void) {
    fflush(stdout);
    if (g_log_latest) fflush(g_log_latest);
}

static void close_logs(void) {
    flush_logs();
    if (g_log_latest) { fclose(g_log_latest); g_log_latest = NULL; }
}

static void log_utf8(const char *s) {
    if (!s || !*s) return;
    fputs(s, stdout);
    if (g_log_latest) fputs(s, g_log_latest);
}

static void log_gbk(const char *gbk_s) {
    if (!gbk_s || !*gbk_s) return;
    wchar_t wstack[1536];
    char ustack[3072];
    int wlen = MultiByteToWideChar(936, 0, gbk_s, -1, NULL, 0);
    if (wlen <= 0) { log_utf8(gbk_s); return; }
    wchar_t *wbuf = (wlen <= (int)(sizeof(wstack) / sizeof(wstack[0])))
        ? wstack : (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!wbuf) { log_utf8(gbk_s); return; }
    MultiByteToWideChar(936, 0, gbk_s, -1, wbuf, wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (ulen > 0) {
        char *ubuf = (ulen <= (int)sizeof(ustack)) ? ustack : (char *)malloc((size_t)ulen);
        if (ubuf) {
            WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, ubuf, ulen, NULL, NULL);
            log_utf8(ubuf);
            if (ubuf != ustack) free(ubuf);
        }
    }
    if (wbuf != wstack) free(wbuf);
}

static uint32_t get_o32_arg(MipsCpu *cpu, int idx) {
    if (idx < 4) return cpu->gpr[4 + idx];
    return cpu->read32(cpu->bus, cpu->gpr[29] + (uint32_t)(idx * 4));
}

static void tap_printf(MipsCpu *cpu) {
    uint32_t fmt_va = cpu->gpr[4];
    char fmt[512];
    int n = 0;
    for (; n < (int)sizeof(fmt) - 1; n++) {
        uint8_t c = cpu->read8(cpu->bus, fmt_va + (uint32_t)n);
        fmt[n] = (char)c;
        if (c == 0) break;
    }
    fmt[n] = 0;
    if (strncmp(fmt, "jz47 put image with ipu", 23) == 0) return;

    char out[1536];
    int pos = 0;
    int arg_idx = 1;
    for (int i = 0; fmt[i] != 0 && pos < (int)sizeof(out) - 64; i++) {
        if (fmt[i] != '%') {
            out[pos++] = fmt[i];
            continue;
        }
        int j = i + 1;
        while (fmt[j] && (fmt[j] == '-' || fmt[j] == '+' || fmt[j] == ' ' || fmt[j] == '#' || fmt[j] == '0' ||
               (fmt[j] >= '0' && fmt[j] <= '9') || fmt[j] == '.' || fmt[j] == 'l' || fmt[j] == 'h')) {
            j++;
        }
        char conv = fmt[j];
        if (!conv) break;
        i = j;

        if (conv == '%') {
            out[pos++] = '%';
        } else if (conv == 's') {
            uint32_t sva = get_o32_arg(cpu, arg_idx++);
            if (sva == 0) {
                pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "(null)");
            } else {
                for (int k = 0; k < 512 && pos < (int)sizeof(out) - 4; k++) {
                    uint8_t ch = cpu->read8(cpu->bus, sva + (uint32_t)k);
                    if (ch == 0) break;
                    out[pos++] = (char)ch;
                }
            }
        } else if (conv == 'c') {
            out[pos++] = (char)get_o32_arg(cpu, arg_idx++);
        } else if (conv == 'd' || conv == 'i') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "%d", (int32_t)get_o32_arg(cpu, arg_idx++));
        } else if (conv == 'u') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "%u", get_o32_arg(cpu, arg_idx++));
        } else if (conv == 'x' || conv == 'X' || conv == 'p') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, (conv == 'X') ? "%X" : "%x", get_o32_arg(cpu, arg_idx++));
        } else {
            out[pos++] = conv;
        }
    }
    out[pos] = 0;
    log_gbk(out);
}

static FILE *g_disks[4] = {NULL, NULL, NULL, NULL};
static const char *g_disk_names[4] = {"disk_a.img", "disk_res.img", "disk_hide.img", "disk_3.img"};
static uint64_t g_nf_reads[4] = {0}, g_nf_writes[4] = {0};

static FILE *get_vdisk(uint32_t dev) {
    uint32_t d = (dev < 4) ? dev : 3;
    if (!g_disks[d]) {
        g_disks[d] = fopen(g_disk_names[d], "r+b");
        if (!g_disks[d]) g_disks[d] = fopen(g_disk_names[d], "w+b");
    }
    return g_disks[d];
}

static int vdisk_read(uint32_t dev, uint32_t lba, uint32_t count, Jz4740Soc *soc, MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = get_vdisk(dev);
    if (!f || count == 0) return -1;
    uint32_t d = (dev < 4) ? dev : 3;
    uint64_t off = (uint64_t)lba * 512ULL;
    size_t total = (size_t)count * 512u;
    _fseeki64(f, (long long)off, SEEK_SET);

    if (buf_va >= 0x80000000u && buf_va < 0xC0000000u) {
        uint32_t p = buf_va & 0x1FFFFFFFu;
        if ((uint64_t)p + total <= JZ_RAM_SIZE) {
            size_t n = fread(soc->ram + p, 1, total, f);
            if (n < total) memset(soc->ram + p + n, 0, total - n);
            g_nf_reads[d] += count;
            return 0;
        }
    }
    uint8_t sec[512];
    for (uint32_t i = 0; i < count; i++) {
        size_t n = fread(sec, 1, 512, f);
        if (n < 512) memset(sec + n, 0, 512 - n);
        for (uint32_t b = 0; b < 512; b++) cpu->write8(cpu->bus, buf_va + i * 512u + b, sec[b]);
    }
    g_nf_reads[d] += count;
    return 0;
}

static int vdisk_write(uint32_t dev, uint32_t lba, uint32_t count, Jz4740Soc *soc, MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = get_vdisk(dev);
    if (!f || count == 0) return -1;
    uint32_t d = (dev < 4) ? dev : 3;
    uint64_t off = (uint64_t)lba * 512ULL;
    size_t total = (size_t)count * 512u;
    _fseeki64(f, (long long)off, SEEK_SET);

    if (buf_va >= 0x80000000u && buf_va < 0xC0000000u) {
        uint32_t p = buf_va & 0x1FFFFFFFu;
        if ((uint64_t)p + total <= JZ_RAM_SIZE) {
            fwrite(soc->ram + p, 1, total, f);
            fflush(f);
            g_nf_writes[d] += count;
            return 0;
        }
    }
    uint8_t sec[512];
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t b = 0; b < 512; b++) sec[b] = cpu->read8(cpu->bus, buf_va + i * 512u + b);
        fwrite(sec, 1, 512, f);
    }
    fflush(f);
    g_nf_writes[d] += count;
    return 0;
}

static int sysinfo_read(MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = fopen("sysinfo.bin", "rb");
    if (!f) return -1;
    uint8_t buf[2048];
    size_t n = fread(buf, 1, 2048, f);
    fclose(f);
    if (n != 2048) return -1;
    for (uint32_t i = 0; i < 2048; i++) cpu->write8(cpu->bus, buf_va + i, buf[i]);
    log_utf8("[HLE] SysInfo_Read <- sysinfo.bin (2048 bytes)\n");
    return 0;
}

static int sysinfo_write(MipsCpu *cpu, uint32_t buf_va) {
    uint8_t buf[2048];
    for (uint32_t i = 0; i < 2048; i++) buf[i] = cpu->read8(cpu->bus, buf_va + i);
    FILE *f = fopen("sysinfo.bin", "wb");
    if (!f) return -1;
    fwrite(buf, 1, 2048, f);
    fclose(f);
    log_utf8("[HLE] SysInfo_Write -> sysinfo.bin (2048 bytes)\n");
    return 0;
}

static volatile LONG g_gui_quit = 0;
static HWND g_main_hwnd = NULL;
static HWND g_keypad_hwnd = NULL;
static HWND g_board_hwnd = NULL;
static int  g_last_board_x = -1;
static int  g_last_board_y = -1;
static uint64_t g_udelay_skips = 0;
static uint64_t g_printf_calls = 0;
static BITMAPINFO g_lcd_bmi = {0};

#define WM_EMU_SET_TITLE (WM_APP + 1)

static CRITICAL_SECTION g_lcd_cs;
static uint32_t *g_lcd_front = NULL;
static char g_title_buf[128] = "BBK T800 Emulator (240x320)";

typedef enum {
    EMU_EV_KEY   = 1,
    EMU_EV_TOUCH = 2,
    EMU_EV_BOARD = 3,
} EmuInputType;

typedef struct {
    EmuInputType type;
    uint32_t     a;
    int          b;
    int          c;
    bool         log_ev;
} EmuInputEvent;

#define EMU_INPUT_Q_CAP 256
static CRITICAL_SECTION g_input_cs;
static EmuInputEvent g_input_q[EMU_INPUT_Q_CAP];
static uint32_t g_input_q_r = 0;
static uint32_t g_input_q_w = 0;
static bool g_input_sync_ready = false;

static void enqueue_input_event(EmuInputEvent ev) {
    if (!g_input_sync_ready) return;
    EnterCriticalSection(&g_input_cs);
    uint32_t nxt = (g_input_q_w + 1u) & (EMU_INPUT_Q_CAP - 1u);
    if (nxt == g_input_q_r) {
        if (ev.type == EMU_EV_TOUCH && !ev.log_ev && ev.a != 0u) {
            uint32_t prev = (g_input_q_w - 1u) & (EMU_INPUT_Q_CAP - 1u);
            if (g_input_q[prev].type == EMU_EV_TOUCH && g_input_q[prev].a != 0u) {
                g_input_q[prev].b = ev.b;
                g_input_q[prev].c = ev.c;
                LeaveCriticalSection(&g_input_cs);
                return;
            }
        }
        g_input_q_r = (g_input_q_r + 1u) & (EMU_INPUT_Q_CAP - 1u);
    }
    g_input_q[g_input_q_w] = ev;
    g_input_q_w = nxt;
    LeaveCriticalSection(&g_input_cs);
}

static void enqueue_t800_key(uint32_t key, bool down, bool also_up) {
    EmuInputEvent ev = { EMU_EV_KEY, key, down ? 1 : 0, also_up ? 1 : 0, false };
    enqueue_input_event(ev);
}

static void enqueue_t800_touch(bool down, int sx, int sy, bool log_ev) {
    EmuInputEvent ev = { EMU_EV_TOUCH, down ? 1u : 0u, sx, sy, log_ev };
    enqueue_input_event(ev);
}

static void enqueue_t800_board(int bx, int by) {
    EmuInputEvent ev = { EMU_EV_BOARD, 0u, bx, by, true };
    enqueue_input_event(ev);
}

static uint32_t g_overlay_key_q[16];
static int g_overlay_key_r = 0;
static int g_overlay_key_w = 0;

static void overlay_key_clear(void) {
    g_overlay_key_r = 0;
    g_overlay_key_w = 0;
}

static void overlay_key_push(uint32_t code) {
    int nxt = (g_overlay_key_w + 1) & 15;
    if (nxt != g_overlay_key_r) {
        g_overlay_key_q[g_overlay_key_w] = code;
        g_overlay_key_w = nxt;
    }
}

static bool overlay_key_pop(uint32_t *out) {
    if (g_overlay_key_r == g_overlay_key_w) return false;
    *out = g_overlay_key_q[g_overlay_key_r];
    g_overlay_key_r = (g_overlay_key_r + 1) & 15;
    return true;
}

static void toggle_helper_window(HWND target) {
    if (!target) return;
    if (IsWindowVisible(target)) {
        ShowWindow(target, SW_HIDE);
    } else {
        ShowWindow(target, SW_SHOW);
        SetForegroundWindow(target);
    }
}

static inline uint32_t ram_r32(const Jz4740Soc *soc, uint32_t paddr) {
    uint32_t v = 0;
    if (paddr + 4 <= JZ_RAM_SIZE) memcpy(&v, soc->ram + paddr, 4);
    return v;
}

static inline void ram_w32(Jz4740Soc *soc, uint32_t paddr, uint32_t v) {
    if (paddr + 4 <= JZ_RAM_SIZE) memcpy(soc->ram + paddr, &v, 4);
}

static bool post_gui_msg(Jz4740Soc *soc, uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    if (!soc || !soc->ram) return false;
    const uint32_t q_pa = 0x008B7AF0u;
    uint32_t pmsg     = ram_r32(soc, q_pa + 0x10u) & 0x1FFFFFFFu;
    uint32_t len      = ram_r32(soc, q_pa + 0x14u);
    uint32_t readpos  = ram_r32(soc, q_pa + 0x18u);
    uint32_t writepos = ram_r32(soc, q_pa + 0x1Cu);
    if (pmsg == 0 || len == 0 || len > 1024u || writepos >= len) return false;
    if ((uint64_t)pmsg + (uint64_t)len * 28u > JZ_RAM_SIZE) return false;
    uint32_t next_w = (writepos + 1u < len) ? (writepos + 1u) : 0u;
    if (next_w == readpos) return false;

    uint32_t slot_pa = pmsg + writepos * 28u;
    ram_w32(soc, slot_pa + 0x00u, hwnd);
    ram_w32(soc, slot_pa + 0x04u, msg);
    ram_w32(soc, slot_pa + 0x08u, wparam);
    ram_w32(soc, slot_pa + 0x0Cu, lparam);
    ram_w32(soc, q_pa + 0x1Cu, next_w);

    uint32_t dw_state = ram_r32(soc, q_pa + 0x00u);
    ram_w32(soc, q_pa + 0x00u, dw_state | 0x40000000u);
    return true;
}

static int map_vk_to_t800_key(WPARAM wp) {
    switch (wp) {
    case VK_UP:     return 0x03; /* 音量+ / 上 */
    case VK_DOWN:   return 0x04; /* 音量- / 下 */
    case VK_LEFT:
    case VK_PRIOR:  return 0x05; /* 上一页 / 左 */
    case VK_RIGHT:
    case VK_NEXT:   return 0x06; /* 下一页 / 右 */
    case VK_RETURN:
    case VK_SPACE:  return 0x00; /* 复读 / 确认播放 */
    case VK_ESCAPE:
    case VK_BACK:
    case 'M':       return 0x9D; /* KEY_FACEPLATE 主菜单/软面板 */
    case 'P':       return 0x9C; /* KEY_PET 宠物乐园 */
    case 'B':       return 0x9B; /* KEY_BOOK 换书/选书 */
    case '1':       return 0x0B; /* 学习 */
    case '2':       return 0x0D; /* 跟读 */
    case '3':       return 0x0A; /* 辅导 */
    case '4':       return 0x09; /* 听力 */
    case '5':       return 0x08; /* 听写 */
    case '6':       return 0x07; /* 测验 */
    case '7':       return 0x01; /* 作业 */
    case '8':       return 0x0C; /* 查词 */
    default:        return -1;
    }
}

static void inject_t800_key(Jz4740Soc *soc, uint32_t key, bool down, bool also_up) {
    if (!soc) return;
    if (down) {
        overlay_key_push(key);
        char kbuf[96];
        snprintf(kbuf, sizeof(kbuf), "[KEY] DOWN code=0x%02X\n", key);
        log_utf8(kbuf);
    }
    if (key < 14u) {
        /* Real hardware keypad via PCA9555 I2C + GPIO IRQ -> g_SysEventQ -> MiniGUI & Handwriting */
        jz_set_hw_key(soc, key, down, also_up);
    } else {
        /* Virtual/bezel hotkeys (0x9B Book, 0x9C Pet, 0x9D Menu/Faceplate) */
        if (down) {
            post_gui_msg(soc, 0, 0x0010u, key, 0);
            if (also_up) post_gui_msg(soc, 0, 0x0012u, key, 0);
        } else {
            post_gui_msg(soc, 0, 0x0012u, key, 0);
        }
    }
}

static void inject_t800_touch(Jz4740Soc *soc, bool down, int sx, int sy) {
    if (!soc) return;
    if (sx < 0) sx = 0; if (sx > 239) sx = 239;
    if (sy < 0) sy = 0; if (sy > 365) sy = 365;
    jz_set_touch(soc, down, sx, sy);
}

#define BOARD_COLS     54
#define BOARD_ROWS     72
#define BOARD_SPLIT_X  27
#define BOARD_PAGE_W   374
#define BOARD_CANVAS_W (BOARD_PAGE_W * 2) /* 748 */
#define BOARD_CANVAS_H 500
#define BOARD_STATUS_H 28

/* Exact calibration mapping 748x500 uncropped HD board_bg.bmp <-> 54x72 firmware grid */
static void board_px_to_xy(int px, int py, int *out_bx, int *out_by) {
    int bx, by;
    if (px < BOARD_PAGE_W) {
        bx = (int)((px - 55.81) / 11.685);
        by = (int)((py - 32.56) / 5.777);
        if (bx < 0) bx = 0;
        if (bx >= BOARD_SPLIT_X) bx = BOARD_SPLIT_X - 1;
    } else {
        int rx = px - BOARD_PAGE_W;
        bx = BOARD_SPLIT_X + (int)((rx - (-7.39)) / 12.494);
        by = (int)((py - (-0.18)) / 6.476);
        if (bx < BOARD_SPLIT_X) bx = BOARD_SPLIT_X;
        if (bx >= BOARD_COLS) bx = BOARD_COLS - 1;
    }
    if (by < 0) by = 0;
    if (by >= BOARD_ROWS) by = BOARD_ROWS - 1;
    *out_bx = bx;
    *out_by = by;
}

static void board_xy_to_px(int bx, int by, int *out_px, int *out_py) {
    if (bx < BOARD_SPLIT_X) {
        *out_px = (int)(55.81 + (bx + 0.5) * 11.685);
        *out_py = (int)(32.56 + (by + 0.5) * 5.777);
    } else {
        int lx = bx - BOARD_SPLIT_X;
        *out_px = BOARD_PAGE_W + (int)(-7.39 + (lx + 0.5) * 12.494);
        *out_py = (int)(-0.18 + (by + 0.5) * 6.476);
    }
}

static HBITMAP g_board_bg_bmp = NULL;

static HBITMAP load_board_bg_bitmap(void) {
    char exe_path[MAX_PATH] = {0};
    if (GetModuleFileNameA(NULL, exe_path, MAX_PATH) > 0) {
        char *slash = strrchr(exe_path, '\\');
        if (!slash) slash = strrchr(exe_path, '/');
        if (slash) {
            snprintf(slash + 1, sizeof(exe_path) - (size_t)(slash + 1 - exe_path), "board_bg.bmp");
            HBITMAP h = (HBITMAP)LoadImageA(NULL, exe_path, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION);
            if (h) return h;
        }
    }
    return (HBITMAP)LoadImageA(NULL, "board_bg.bmp", IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION);
}

static void inject_t800_board(Jz4740Soc *soc, int bx, int by) {
    if (!soc) return;
    if (bx < 0) bx = 0; if (bx >= BOARD_COLS) bx = BOARD_COLS - 1;
    if (by < 0) by = 0; if (by >= BOARD_ROWS) by = BOARD_ROWS - 1;
    uint32_t active_hwnd = ram_r32(soc, 0x006290F0u);
    if (active_hwnd == 0) active_hwnd = ram_r32(soc, 0x006290ECu);
    if (active_hwnd == 0) active_hwnd = ram_r32(soc, 0x006C5178u);
    uint32_t wp = ((uint32_t)bx << 16) | ((uint32_t)by & 0xFFFFu);
    post_gui_msg(soc, active_hwnd, 0x0843u, wp, 0);
    const char *side = (bx < BOARD_SPLIT_X) ? "left" : "right";
    char bbuf[128];
    snprintf(bbuf, sizeof(bbuf), "[BOARD] CLICK side=%s pos=(%d,%d) hwnd=0x%08X wParam=0x%08X\n",
             side, bx, by, active_hwnd, wp);
    log_utf8(bbuf);
}

static void drain_input_events(Jz4740Soc *soc) {
    if (!g_input_sync_ready || !soc) return;
    for (;;) {
        EmuInputEvent batch[64];
        int cnt = 0;
        EnterCriticalSection(&g_input_cs);
        while (g_input_q_r != g_input_q_w && cnt < 64) {
            batch[cnt++] = g_input_q[g_input_q_r];
            g_input_q_r = (g_input_q_r + 1u) & (EMU_INPUT_Q_CAP - 1u);
        }
        LeaveCriticalSection(&g_input_cs);
        if (cnt == 0) break;

        for (int i = 0; i < cnt; i++) {
            const EmuInputEvent *ev = &batch[i];
            if (ev->type == EMU_EV_KEY) {
                inject_t800_key(soc, ev->a, ev->b != 0, ev->c != 0);
            } else if (ev->type == EMU_EV_TOUCH) {
                bool down = (ev->a != 0u);
                inject_t800_touch(soc, down, ev->b, ev->c);
                if (ev->log_ev) {
                    char tbuf[128];
                    snprintf(tbuf, sizeof(tbuf),
                             down ? "\n[TOUCH] DOWN screen=(%d,%d)\n" : "[TOUCH] UP screen=(%d,%d)\n",
                             ev->b, ev->c);
                    log_utf8(tbuf);
                }
            } else if (ev->type == EMU_EV_BOARD) {
                inject_t800_board(soc, ev->b, ev->c);
            }
        }
    }
}

static void draw_board_window(HWND hwnd, HDC hdc) {
    RECT client = {0};
    GetClientRect(hwnd, &client);
    int cw = client.right - client.left;
    int ch = client.bottom - client.top;
    if (cw <= 0 || ch <= 0) return;

    HDC memdc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ old_bmp = SelectObject(memdc, bmp);

    HBRUSH bg_brush = CreateSolidBrush(RGB(240, 242, 245));
    FillRect(memdc, &client, bg_brush);
    DeleteObject(bg_brush);

    int split_px = BOARD_PAGE_W; /* 374 */

    if (g_board_bg_bmp) {
        BITMAP bm;
        GetObject(g_board_bg_bmp, sizeof(bm), &bm);
        HDC bgdc = CreateCompatibleDC(memdc);
        HGDIOBJ old_bg = SelectObject(bgdc, g_board_bg_bmp);
        if (bm.bmWidth == BOARD_CANVAS_W && bm.bmHeight == BOARD_CANVAS_H) {
            BitBlt(memdc, 0, 0, BOARD_CANVAS_W, BOARD_CANVAS_H, bgdc, 0, 0, SRCCOPY);
        } else {
            SetStretchBltMode(memdc, HALFTONE);
            StretchBlt(memdc, 0, 0, BOARD_CANVAS_W, BOARD_CANVAS_H,
                       bgdc, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
        }
        SelectObject(bgdc, old_bg);
        DeleteDC(bgdc);
    } else {
        RECT left_rc = {2, 2, split_px - 4, BOARD_CANVAS_H - 2};
        RECT right_rc = {split_px + 4, 2, BOARD_CANVAS_W - 2, BOARD_CANVAS_H - 2};
        HBRUSH paper_brush = CreateSolidBrush(RGB(252, 251, 246));
        FillRect(memdc, &left_rc, paper_brush);
        FillRect(memdc, &right_rc, paper_brush);
        DeleteObject(paper_brush);

        RECT spine_rc = {split_px - 4, 2, split_px + 4, BOARD_CANVAS_H - 2};
        HBRUSH spine_brush = CreateSolidBrush(RGB(224, 227, 232));
        FillRect(memdc, &spine_rc, spine_brush);
        DeleteObject(spine_brush);

        HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(236, 236, 232));
        HPEN major_pen = CreatePen(PS_SOLID, 1, RGB(214, 218, 224));
        HGDIOBJ old_gpen = SelectObject(memdc, grid_pen);
        for (int col = 1; col < BOARD_COLS; col++) {
            SelectObject(memdc, (col % 5 == 0) ? major_pen : grid_pen);
            int x = (col * BOARD_CANVAS_W) / BOARD_COLS;
            MoveToEx(memdc, x, 2, NULL);
            LineTo(memdc, x, BOARD_CANVAS_H - 2);
        }
        for (int row = 1; row < BOARD_ROWS; row++) {
            SelectObject(memdc, (row % 5 == 0) ? major_pen : grid_pen);
            int y = (row * BOARD_CANVAS_H) / BOARD_ROWS;
            MoveToEx(memdc, 2, y, NULL);
            LineTo(memdc, BOARD_CANVAS_W - 2, y);
        }
        SelectObject(memdc, old_gpen);
        DeleteObject(grid_pen);
        DeleteObject(major_pen);
    }

    HPEN border_pen = CreatePen(PS_SOLID, 2, RGB(120, 130, 145));
    HGDIOBJ old_pen = SelectObject(memdc, border_pen);
    HGDIOBJ old_brush = SelectObject(memdc, GetStockObject(NULL_BRUSH));
    Rectangle(memdc, 1, 1, BOARD_CANVAS_W - 1, BOARD_CANVAS_H - 1);
    MoveToEx(memdc, split_px, 1, NULL);
    LineTo(memdc, split_px, BOARD_CANVAS_H - 1);
    SelectObject(memdc, old_brush);
    SelectObject(memdc, old_pen);
    DeleteObject(border_pen);

    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HGDIOBJ old_font = SelectObject(memdc, font);
    SetBkMode(memdc, TRANSPARENT);
    if (!g_board_bg_bmp) {
        SetTextColor(memdc, RGB(90, 100, 115));
        RECT lbl_l = {10, 6, split_px - 10, 26};
        RECT lbl_r = {split_px + 10, 6, BOARD_CANVAS_W - 10, 26};
        DrawTextW(memdc, L"\u5DE6\u9875 (Left: X 0~26, Y 0~71)", -1, &lbl_l, DT_LEFT | DT_SINGLELINE);
        DrawTextW(memdc, L"\u53F3\u9875 (Right: X 27~53, Y 0~71)", -1, &lbl_r, DT_LEFT | DT_SINGLELINE);
    }

    if (g_last_board_x >= 0 && g_last_board_y >= 0) {
        int px = 0, py = 0;
        board_xy_to_px(g_last_board_x, g_last_board_y, &px, &py);
        HPEN mark_pen = CreatePen(PS_SOLID, 2, RGB(220, 40, 40));
        old_pen = SelectObject(memdc, mark_pen);
        old_brush = SelectObject(memdc, GetStockObject(NULL_BRUSH));
        Ellipse(memdc, px - 7, py - 7, px + 8, py + 8);
        MoveToEx(memdc, px - 11, py, NULL);
        LineTo(memdc, px + 12, py);
        MoveToEx(memdc, px, py - 11, NULL);
        LineTo(memdc, px, py + 12);
        SelectObject(memdc, old_brush);
        SelectObject(memdc, old_pen);
        DeleteObject(mark_pen);
    }

    RECT status_rc = {0, BOARD_CANVAS_H, cw, ch};
    HBRUSH status_bg = CreateSolidBrush(RGB(230, 233, 238));
    FillRect(memdc, &status_rc, status_bg);
    DeleteObject(status_bg);

    wchar_t status_buf[160];
    if (g_last_board_x >= 0) {
        const wchar_t *side = (g_last_board_x < BOARD_SPLIT_X) ? L"\u5DE6\u9875" : L"\u53F3\u9875";
        swprintf(status_buf, 160,
                 L" %s | \u70B9\u8BFB\u5750\u6807: (X=%d, Y=%d) | \u8303\u56F4: 54x72",
                 side, g_last_board_x, g_last_board_y);
    } else {
        swprintf(status_buf, 160,
                 L" \u70B9\u51FB\u5DE6\u9875\u6216\u53F3\u9875\u6A21\u62DF\u7535\u78C1\u70B9\u8BFB\u7B14\u89E6\u70B9 (54x72 \u539F\u751F\u5750\u6807\u77EB\u6B63 | F2 \u663E\u793A/\u9690\u85CF)");
    }
    SetTextColor(memdc, RGB(35, 40, 48));
    DrawTextW(memdc, status_buf, -1, &status_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    SelectObject(memdc, old_font);
    BitBlt(hdc, 0, 0, cw, ch, memdc, 0, 0, SRCCOPY);
    SelectObject(memdc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(memdc);
}

static LRESULT CALLBACK BoardWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        draw_board_window(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (g_input_sync_ready) {
        if (msg == WM_LBUTTONDOWN) {
            int px = (int)(short)LOWORD(lp);
            int py = (int)(short)HIWORD(lp);
            if (py >= 0 && py < BOARD_CANVAS_H) {
                int bx = 0, by = 0;
                board_px_to_xy(px, py, &bx, &by);
                g_last_board_x = bx;
                g_last_board_y = by;
                enqueue_t800_board(bx, by);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
        }
        if (msg == WM_KEYDOWN && !(lp & (1 << 30))) {
            if (wp == VK_F1) { toggle_helper_window(g_keypad_hwnd); return 0; }
            if (wp == VK_F2) { toggle_helper_window(g_board_hwnd);  return 0; }
            int k = map_vk_to_t800_key(wp);
            if (k >= 0) {
                enqueue_t800_key((uint32_t)k, true, false);
                return 0;
            }
        }
        if (msg == WM_KEYUP) {
            int k = map_vk_to_t800_key(wp);
            if (k >= 0) {
                enqueue_t800_key((uint32_t)k, false, false);
                return 0;
            }
        }
    }
    if (msg == WM_CLOSE) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND create_board_window(HINSTANCE hInst, HWND ref_hwnd) {
    if (!g_board_bg_bmp) {
        g_board_bg_bmp = load_board_bg_bitmap();
    }
    WNDCLASSW wc = {0};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = BoardWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorA(NULL, IDC_CROSS);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"BBKT800BoardWindow";
    RegisterClassW(&wc);

    RECT rrc = {0, 0, 0, 0};
    GetWindowRect(ref_hwnd, &rrc);
    RECT rc = {0, 0, BOARD_CANVAS_W, BOARD_CANVAS_H + BOARD_STATUS_H};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int scr_w = GetSystemMetrics(SM_CXSCREEN);
    int wx = rrc.right + 10;
    if (wx + ww > scr_w) wx = (scr_w > ww) ? (scr_w - ww - 10) : 0;
    int wy = rrc.top;

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"T800 \u6A21\u62DF\u70B9\u8BFB\u677F (\u5DE6\u9875 + \u53F3\u9875)", style,
        wx, wy, ww, wh, NULL, NULL, hInst, NULL);
    if (!hwnd) return NULL;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

typedef struct {
    int id;
    uint32_t code;
    const wchar_t *label;
} KeypadBtnSpec;

static const KeypadBtnSpec g_op_btns[] = {
    {201, 0x00u, L"\u786E\u8BA4 (OK)"},               /* 确认 (OK) */
    {202, 0x9Du, L"\u8FD4\u56DE (Back)"},             /* 返回 (Back) */
    {203, 0x05u, L"\u4E0A\u4E00\u9875 (\u2190)"},     /* 上一页 (←) */
    {204, 0x06u, L"\u4E0B\u4E00\u9875 (\u2192)"},     /* 下一页 (→) */
    {205, 0x03u, L"\u97F3\u91CF+ (\u2191)"},         /* 音量+ (↑) */
    {206, 0x04u, L"\u97F3\u91CF- (\u2193)"},         /* 音量- (↓) */
    {207, 0x02u, L"\u8BED\u901F\u5207\u6362"},       /* 语速切换 */
    {208, 0x0Bu, L"\u56DE\u5230\u5B66\u4E60"},       /* 回到学习 */
};

static const KeypadBtnSpec g_mod_btns[] = {
    {301, 0x9Du, L"\u4E3B\u83DC\u5355/\u9762\u677F"}, /* 主菜单/面板 */
    {302, 0x9Cu, L"\u5BA0\u7269\u4E50\u56ED"},       /* 宠物乐园 */
    {303, 0x9Bu, L"\u6362\u4E66/\u9009\u4E66"},       /* 换书/选书 */
    {304, 0x0Bu, L"\u5B66\u4E60/\u70B9\u8BFB"},       /* 学习/点读 */
    {305, 0x0Du, L"\u8DDF\u8BFB\u8BC4\u6D4B"},       /* 跟读评测 */
    {306, 0x0Au, L"\u8F85\u5BFC\u8BB2\u89E3"},       /* 辅导讲解 */
    {307, 0x09u, L"\u542C\u529B\u8BAD\u7EC3"},       /* 听力训练 */
    {308, 0x08u, L"\u5355\u8BCD\u542C\u5199"},       /* 单词听写 */
    {309, 0x07u, L"\u5355\u5143\u6D4B\u9A8C"},       /* 单元测验 */
    {310, 0x01u, L"\u8BFE\u540E\u4F5C\u4E1A"},       /* 课后作业 */
    {311, 0x0Cu, L"\u67E5\u8BCD\u8BC6\u522B"},       /* 查词识别 */
    {312, 0x00u, L"\u590D\u8BFB\u64AD\u653E"},       /* 复读播放 */
};

static LRESULT CALLBACK KeypadWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND && g_input_sync_ready && HIWORD(wp) == BN_CLICKED) {
        int id = LOWORD(wp);
        for (size_t i = 0; i < sizeof(g_op_btns) / sizeof(g_op_btns[0]); i++) {
            if (g_op_btns[i].id == id) {
                enqueue_t800_key(g_op_btns[i].code, true, true);
                break;
            }
        }
        for (size_t i = 0; i < sizeof(g_mod_btns) / sizeof(g_mod_btns[0]); i++) {
            if (g_mod_btns[i].id == id) {
                enqueue_t800_key(g_mod_btns[i].code, true, true);
                break;
            }
        }
        if (g_main_hwnd) SetFocus(g_main_hwnd);
        return 0;
    }
    if (g_input_sync_ready && msg == WM_KEYDOWN && !(lp & (1 << 30))) {
        int k = map_vk_to_t800_key(wp);
        if (k >= 0) {
            enqueue_t800_key((uint32_t)k, true, false);
            return 0;
        }
    }
    if (g_input_sync_ready && msg == WM_KEYUP) {
        int k = map_vk_to_t800_key(wp);
        if (k >= 0) {
            enqueue_t800_key((uint32_t)k, false, false);
            return 0;
        }
    }
    if (msg == WM_CLOSE) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND create_keypad_window(HINSTANCE hInst, HWND main_hwnd) {
    WNDCLASSW wc = {0};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = KeypadWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BBKT800KeypadWindow";
    RegisterClassW(&wc);

    RECT mrc = {0, 0, 0, 0};
    GetWindowRect(main_hwnd, &mrc);
    RECT rc = {0, 0, 256, 530};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"T800 \u72EC\u7ACB\u6309\u952E", style,
        mrc.right + 10, mrc.top, rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, hInst, NULL);
    if (!hwnd) return NULL;

    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    HWND grp_op = CreateWindowExW(
        0, L"BUTTON", L"\u5E38\u7528\u64CD\u4F5C", /* 常用操作 */
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        10, 8, 236, 198, hwnd, NULL, hInst, NULL);
    SendMessageW(grp_op, WM_SETFONT, (WPARAM)font, TRUE);

    size_t op_cnt = sizeof(g_op_btns) / sizeof(g_op_btns[0]);
    for (size_t i = 0; i < op_cnt; i++) {
        int col = (int)(i % 2);
        int row = (int)(i / 2);
        int bx = 20 + col * 112;
        int by = 30 + row * 42;
        HWND btn = CreateWindowExW(
            0, L"BUTTON", g_op_btns[i].label,
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, by, 104, 34, hwnd, (HMENU)(INT_PTR)g_op_btns[i].id, hInst, NULL);
        SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
    }

    HWND grp_mod = CreateWindowExW(
        0, L"BUTTON", L"\u529F\u80FD\u6A21\u5757", /* 功能模块 */
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        10, 214, 236, 268, hwnd, NULL, hInst, NULL);
    SendMessageW(grp_mod, WM_SETFONT, (WPARAM)font, TRUE);

    size_t mod_cnt = sizeof(g_mod_btns) / sizeof(g_mod_btns[0]);
    for (size_t i = 0; i < mod_cnt; i++) {
        int col = (int)(i % 2);
        int row = (int)(i / 2);
        int bx = 20 + col * 112;
        int by = 236 + row * 40;
        HWND btn = CreateWindowExW(
            0, L"BUTTON", g_mod_btns[i].label,
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, by, 104, 34, hwnd, (HMENU)(INT_PTR)g_mod_btns[i].id, hInst, NULL);
        SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
    }

    HWND hint = CreateWindowExW(
        0, L"STATIC",
        L"\u5FEB\u6377\u952E: \u2190\u2192\u7FFB\u9875  \u2191\u2193\u97F3\u91CF  Enter\u786E\u8BA4  F1:\u6309\u952E\nEsc/M:\u8FD4\u56DE\u4E3B\u83DC\u5355  P:\u5BA0\u7269  B:\u6362\u4E66  F2:\u70B9\u8BFB\u677F",
        WS_CHILD | WS_VISIBLE | SS_CENTER,
        8, 488, 240, 36, hwnd, NULL, hInst, NULL);
    SendMessageW(hint, WM_SETFONT, (WPARAM)font, TRUE);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

static void draw_bezel_bar(HDC hdc) {
    RECT bar = {0, 640, 480, 700};
    HBRUSH bg = CreateSolidBrush(RGB(232, 236, 242));
    FillRect(hdc, &bar, bg);
    DeleteObject(bg);

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(170, 180, 195));
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(WHITE_BRUSH));
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HGDIOBJ old_font = SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(30, 40, 60));

    static const wchar_t *labels[3] = {
        L"\u4E3B\u83DC\u5355 / \u9762\u677F (Esc)",
        L"\u5BA0\u7269\u4E50\u56ED (P)",
        L"\u6362\u4E66 / \u9009\u4E66 (B)"
    };
    for (int i = 0; i < 3; i++) {
        RECT r = {6 + i * 158, 646, 6 + i * 158 + 152, 694};
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, 8, 8);
        DrawTextW(hdc, labels[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(hdc, old_font);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
}

static bool g_touch_on_lcd = false;
static int  g_last_touch_sx = -1;
static int  g_last_touch_sy = -1;

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY || msg == WM_CLOSE) {
        InterlockedExchange(&g_gui_quit, 1);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (msg == WM_EMU_SET_TITLE) {
        char local_title[128];
        EnterCriticalSection(&g_lcd_cs);
        memcpy(local_title, g_title_buf, sizeof(local_title));
        LeaveCriticalSection(&g_lcd_cs);
        local_title[sizeof(local_title) - 1] = 0;
        SetWindowTextA(hwnd, local_title);
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC phdc = BeginPaint(hwnd, &ps);
        EnterCriticalSection(&g_lcd_cs);
        if (g_lcd_front) {
            StretchDIBits(phdc, 0, 0, 480, 640, 0, 0, 240, 320,
                          g_lcd_front, &g_lcd_bmi, DIB_RGB_COLORS, SRCCOPY);
        }
        LeaveCriticalSection(&g_lcd_cs);
        draw_bezel_bar(phdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (g_input_sync_ready) {
        if (msg == WM_KEYDOWN && !(lp & (1 << 30))) {
            if (wp == VK_F1) { toggle_helper_window(g_keypad_hwnd); return 0; }
            if (wp == VK_F2) { toggle_helper_window(g_board_hwnd);  return 0; }
            int k = map_vk_to_t800_key(wp);
            if (k >= 0) {
                enqueue_t800_key((uint32_t)k, true, false);
                return 0;
            }
        }
        if (msg == WM_KEYUP) {
            int k = map_vk_to_t800_key(wp);
            if (k >= 0) {
                enqueue_t800_key((uint32_t)k, false, false);
                return 0;
            }
        }
        int mx = (int)(short)LOWORD(lp);
        int my = (int)(short)HIWORD(lp);
        int sx = mx / 2;
        int sy = my / 2;
        if (sx < 0) sx = 0; if (sx > 239) sx = 239;
        if (sy < 0) sy = 0;
        if (msg == WM_LBUTTONDOWN) {
            if (my >= 640 && my < 700) {
                uint32_t code = (mx < 160) ? 0x9Du : (mx < 320 ? 0x9Cu : 0x9Bu);
                enqueue_t800_key(code, true, true);
                return 0;
            }
            if (my >= 0 && my < 640) {
                if (sy > 319) sy = 319;
                g_touch_on_lcd = true;
                g_last_touch_sx = sx;
                g_last_touch_sy = sy;
                SetCapture(hwnd);
                enqueue_t800_touch(true, sx, sy, true);
                return 0;
            }
        }
        if (msg == WM_MOUSEMOVE && g_touch_on_lcd && (wp & MK_LBUTTON)) {
            if (sy > 319) sy = 319;
            if (sx != g_last_touch_sx || sy != g_last_touch_sy) {
                g_last_touch_sx = sx;
                g_last_touch_sy = sy;
                enqueue_t800_touch(true, sx, sy, false);
            }
            return 0;
        }
        if (msg == WM_LBUTTONUP && g_touch_on_lcd) {
            g_touch_on_lcd = false;
            ReleaseCapture();
            if (sy > 319) sy = 319;
            enqueue_t800_touch(false, sx, sy, true);
            return 0;
        }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

enum {
    HLE_PRINTF = 1,
    HLE_UDELAY = 2,
    HLE_NF_INIT = 3,
    HLE_NF_OPEN = 4,
    HLE_NF_TOTAL = 5,
    HLE_NF_READ = 6,
    HLE_NF_WRITE = 7,
    HLE_SYSINFO_READ = 8,
    HLE_SYSINFO_WRITE = 9,
    HLE_LOAD_AVI = 10,
    HLE_LOAD_FLASH = 11,
    HLE_OVERLAY_GETKEY = 14,
};

static void preload_bootloader_splash(Jz4740Soc *soc) {
    /* On real T800 hardware, the NAND bootloader renders the 240x320 RGB565
     * "点读机T800 听说王" boot splash into framebuffer 0x81F82000 (180° rotated)
     * before jumping to sec0_kernel.bin (0x80004000). The kernel then only
     * overlays the 93x43 "听说王" badge on top of it at (145, 33).
     * The exact same 240x320 splash bitmap is embedded at 0x8042AF50 in sec0_kernel.bin. */
    const uint32_t splash_pa = 0x0042AF50u;
    const uint32_t fb_pa     = 0x01F82000u;
    const uint32_t total     = 240u * 320u;
    if (!soc || !soc->ram) return;
    if (splash_pa + total * 2u > JZ_RAM_SIZE || fb_pa + total * 2u > JZ_RAM_SIZE) return;

    const uint16_t *src = (const uint16_t *)(soc->ram + splash_pa);
    uint64_t nz = 0;
    for (uint32_t i = 0; i < total; i += 64u) {
        if (src[i] != 0) nz++;
    }
    if (nz < 100u) return;

    uint16_t *dst = (uint16_t *)(soc->ram + fb_pa);
    for (uint32_t i = 0; i < total; i++) {
        dst[total - 1u - i] = src[i];
    }
    /* Seed initial LCDC descriptor so even early frames display the splash cleanly */
    ram_w32(soc, 0x00629AA0u, 0x00629AA0u);
    ram_w32(soc, 0x00629AA4u, fb_pa);
    soc->lcdc_regs[0x40 / 4] = 0x00629AA0u;
}

static int load_overlay_bin(Jz4740Soc *soc, const char *rel_path, uint32_t load_vaddr) {
    FILE *f = fopen(rel_path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t poff = load_vaddr & 0x1FFFFFFFu;
    if (sz <= 0 || (uint64_t)poff + (uint64_t)sz > JZ_RAM_SIZE) {
        fclose(f);
        return -1;
    }
    size_t nr = fread(soc->ram + poff, 1, (size_t)sz, f);
    fclose(f);
    if (nr != (size_t)sz) return -1;
    jit_invalidate_all();
    char obuf[256];
    snprintf(obuf, sizeof(obuf), "[HLE] Loaded overlay %s (%zu bytes) -> 0x%08X\n",
             rel_path, nr, load_vaddr);
    log_utf8(obuf);
    return 0;
}

static void patch_hle_hook(uint8_t *ram, uint32_t va, uint32_t id) {
    uint32_t off = va & 0x1FFFFFFFu;
    if (off + 4 <= JZ_RAM_SIZE) {
        uint32_t op = 0xFC000000u | (id & 0xFFFFu);
        memcpy(ram + off, &op, 4);
    }
}

static void patch_all_hle_hooks(uint8_t *ram) {
    patch_hle_hook(ram, 0x80005FDCu, HLE_PRINTF);
    patch_hle_hook(ram, 0x800043A0u, HLE_UDELAY);
    patch_hle_hook(ram, 0x801C3B94u, HLE_NF_INIT);
    patch_hle_hook(ram, 0x801C3BE8u, HLE_NF_OPEN);
    patch_hle_hook(ram, 0x801C3BF0u, HLE_NF_TOTAL);
    patch_hle_hook(ram, 0x801C3810u, HLE_NF_READ);
    patch_hle_hook(ram, 0x801C39ACu, HLE_NF_WRITE);
    patch_hle_hook(ram, 0x801BB5CCu, HLE_SYSINFO_READ);
    patch_hle_hook(ram, 0x801BB6E0u, HLE_SYSINFO_WRITE);
    patch_hle_hook(ram, 0x8005C098u, HLE_LOAD_AVI);
    patch_hle_hook(ram, 0x8005C1D8u, HLE_LOAD_FLASH);
    patch_hle_hook(ram, 0x800E6E60u, HLE_OVERLAY_GETKEY);
}

static bool handle_hle(MipsCpu *cpu, uint32_t id) {
    Jz4740Soc *soc = (Jz4740Soc *)cpu->bus;
    switch (id) {
    case HLE_PRINTF:
        g_printf_calls++;
        tap_printf(cpu);
        cpu->gpr[2] = 0;
        break;
    case HLE_UDELAY: {
        g_udelay_skips++;
        uint32_t usec = cpu->gpr[4];
        if (usec == 0u) usec = 1u;
        if (usec > 1000u) usec = 1000u;
        uint32_t cyc = usec * 336u;
        cpu->cycles += (uint64_t)cyc;
        cpu->cp0[9][0] += cyc;
        jz_tick(soc, cyc);
        break;
    }
    case HLE_NF_INIT:
    case HLE_NF_OPEN:
        cpu->gpr[2] = 0;
        break;
    case HLE_NF_TOTAL: {
        uint32_t dev = cpu->gpr[4];
        uint32_t min_secs = (dev == 0) ? 0x100000u : ((dev == 2) ? 0x10000u : 0x80000u);
        FILE *df = get_vdisk(dev);
        uint32_t secs = min_secs;
        if (df) {
            _fseeki64(df, 0, SEEK_END);
            uint64_t sz = (uint64_t)_ftelli64(df);
            uint32_t fsecs = (uint32_t)(sz / 512ULL);
            if (fsecs > secs) secs = fsecs;
        }
        cpu->gpr[2] = secs;
        break;
    }
    case HLE_NF_READ:
        cpu->gpr[2] = (uint32_t)vdisk_read(cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], soc, cpu, cpu->gpr[7]);
        break;
    case HLE_NF_WRITE:
        cpu->gpr[2] = (uint32_t)vdisk_write(cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], soc, cpu, cpu->gpr[7]);
        break;
    case HLE_SYSINFO_READ:
        cpu->gpr[2] = (uint32_t)sysinfo_read(cpu, cpu->gpr[4]);
        break;
    case HLE_SYSINFO_WRITE:
        cpu->gpr[2] = (uint32_t)sysinfo_write(cpu, cpu->gpr[4]);
        break;
    case HLE_LOAD_AVI:
        overlay_key_clear();
        cpu->gpr[2] = (uint32_t)load_overlay_bin(soc, "..\\unpacked\\t800os\\sec1_mplayer.bin", 0x81C00020u);
        break;
    case HLE_LOAD_FLASH:
        overlay_key_clear();
        cpu->gpr[2] = (uint32_t)load_overlay_bin(soc, "..\\unpacked\\t800os\\sec2_engine.bin", 0x81C00020u);
        break;
    case HLE_OVERLAY_GETKEY: {
        uint32_t ok = 0;
        if (overlay_key_pop(&ok)) {
            if (cpu->gpr[4]) cpu->write32(cpu->bus, cpu->gpr[4], ok);
            cpu->gpr[2] = ok;
        } else {
            cpu->gpr[2] = 0;
        }
        break;
    }
    default:
        return false;
    }
    cpu->pc = cpu->gpr[31];
    cpu->next_pc = cpu->pc + 4;
    cpu->in_delay_slot = false;
    return true;
}

typedef struct {
    MipsCpu   *cpu;
    Jz4740Soc *soc;
    HWND       main_hwnd;
} EmuThreadCtx;

static DWORD WINAPI emu_thread_proc(LPVOID param) {
    EmuThreadCtx *ctx = (EmuThreadCtx *)param;
    MipsCpu *cpu = ctx->cpu;
    Jz4740Soc *soc = ctx->soc;

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    uint32_t *back_bgra = (uint32_t *)calloc(240u * 320u, 4u);

    LARGE_INTEGER qpf, qpc_start, qpc_now, qpc_prev, qpc_render, qpc_stat;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc_stat);
    qpc_prev = qpc_stat;
    qpc_render = qpc_stat;
    uint64_t stat_cycles = cpu->cycles;
    uint32_t frames = 0;
    const double target_hz = 336000000.0; /* Real JZ4740 336 MHz clock */
    double cyc_budget = target_hz * 0.016;

    while (InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0 && !cpu->halted) {
        drain_input_events(soc);

        QueryPerformanceCounter(&qpc_start);
        {
            double dt = (double)(qpc_start.QuadPart - qpc_prev.QuadPart) / (double)qpf.QuadPart;
            qpc_prev = qpc_start;
            if (dt > 0.05) dt = 0.05;
            cyc_budget += dt * target_hz;
            if (cyc_budget > target_hz * 0.032) cyc_budget = target_hz * 0.032;
        }
        double frame_budget = (double)qpf.QuadPart * 0.016;
        while (cyc_budget > 0.0 && !cpu->halted && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0) {
            int batch = (soc->touch_down || soc->sadc_q_r != soc->sadc_q_w) ? 512 : 2048;
            for (uint32_t i = 0; i < 64u && cyc_budget > 0.0 && !cpu->halted; i++) {
                if ((i & 7u) == 0u && g_input_q_r != g_input_q_w) {
                    drain_input_events(soc);
                }
                uint64_t cyc_before = cpu->cycles;
                int ran = jit_run_batch(cpu, batch);
                if (ran > 0) {
                    cyc_budget -= (double)(cpu->cycles - cyc_before);
                    jz_tick(soc, (uint32_t)ran);
                    mips_check_interrupt(cpu, jz_get_ip_lines(soc));
                } else {
                    break;
                }
            }
            QueryPerformanceCounter(&qpc_now);
            if ((double)(qpc_now.QuadPart - qpc_start.QuadPart) >= frame_budget) break;
        }

        QueryPerformanceCounter(&qpc_now);
        if (back_bgra && (double)(qpc_now.QuadPart - qpc_render.QuadPart) >= frame_budget) {
            uint32_t w = 240, h = 320;
            if (jz_render_fb_bgra(soc, back_bgra, &w, &h, NULL)) {
                EnterCriticalSection(&g_lcd_cs);
                if (g_lcd_front) {
                    memcpy(g_lcd_front, back_bgra, 240u * 320u * 4u);
                }
                LeaveCriticalSection(&g_lcd_cs);
                RECT lcd_rc = {0, 0, 480, 640};
                InvalidateRect(ctx->main_hwnd, &lcd_rc, FALSE);
            }
            qpc_render = qpc_now;
            frames++;
        }

        double sec = (double)(qpc_now.QuadPart - qpc_stat.QuadPart) / (double)qpf.QuadPart;
        if (sec >= 1.0) {
            double mips = (double)(cpu->cycles - stat_cycles) / (sec * 1e6);
            EnterCriticalSection(&g_lcd_cs);
            snprintf(g_title_buf, sizeof(g_title_buf),
                     "BBK T800 Emulator (240x320) - %.1f MIPS | %u FPS",
                     mips, (unsigned)(frames / sec + 0.5));
            LeaveCriticalSection(&g_lcd_cs);
            PostMessageA(ctx->main_hwnd, WM_EMU_SET_TITLE, 0, 0);
            qpc_stat = qpc_now;
            stat_cycles = cpu->cycles;
            frames = 0;
            flush_logs();
        }

        if (cyc_budget <= 0.0 && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0 && !cpu->halted) {
            Sleep(1);
        }
    }

    if (cpu->halted && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0) {
        PostMessageA(ctx->main_hwnd, WM_CLOSE, 0, 0);
    }

    free(back_bgra);
    if (SUCCEEDED(co_hr)) CoUninitialize();
    return 0;
}

int main(int argc, char **argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, NULL, _IOFBF, 4096);
    {
        char exe_dir[MAX_PATH];
        DWORD len = GetModuleFileNameA(NULL, exe_dir, sizeof(exe_dir));
        if (len > 0 && len < sizeof(exe_dir)) {
            char *slash = strrchr(exe_dir, '\\');
            if (slash) { *slash = 0; SetCurrentDirectoryA(exe_dir); }
        }
    }
    const char *fw_path = "..\\unpacked\\t800os\\sec0_kernel.bin";
    const char *fb_path = "fb.bmp";
    uint64_t max_steps = 20000000ULL;
    bool verbose_mmio = false;
    bool gui_mode = true;
    bool auto_cal = false;
    bool test_mic = false;
    int inject_key = -1;
    bool inject_key_done = false;
    bool has_inject_touch = false;
    int inject_tx = 0, inject_ty = 0;
    int inject_touch_stage = 0;
    bool has_inject_touch2 = false;
    int inject_tx2 = 0, inject_ty2 = 0;
    int inject_touch2_stage = 0;
    bool has_inject_touch3 = false;
    int inject_tx3 = 0, inject_ty3 = 0;
    int inject_touch3_stage = 0;
    bool has_inject_touch4 = false;
    int inject_tx4 = 0, inject_ty4 = 0;
    int inject_touch4_stage = 0;
    int inject_key2 = -1;
    bool inject_key2_done = false;
    bool has_inject_board = false;
    int inject_bx = 0, inject_by = 0;
    bool inject_board_done = false;
    bool has_inject_stroke = false;
    int stroke_x0 = 0, stroke_y0 = 0, stroke_x1 = 0, stroke_y1 = 0;
    uint64_t stroke_start_cycles = 900000000ULL;
    int stroke_step = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 0);
            gui_mode = false;
        } else if (strcmp(argv[i], "-headless") == 0) {
            gui_mode = false;
        } else if (strcmp(argv[i], "-dump-fb") == 0 && i + 1 < argc) {
            fb_path = argv[++i];
        } else if (strcmp(argv[i], "-inject-key") == 0 && i + 1 < argc) {
            inject_key = (int)strtol(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-inject-touch") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx, &inject_ty) == 2) {
                has_inject_touch = true;
            }
        } else if (strcmp(argv[i], "-inject-touch2") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx2, &inject_ty2) == 2) {
                has_inject_touch2 = true;
            }
        } else if (strcmp(argv[i], "-inject-touch3") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx3, &inject_ty3) == 2) {
                has_inject_touch3 = true;
            }
        } else if (strcmp(argv[i], "-inject-touch4") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx4, &inject_ty4) == 2) {
                has_inject_touch4 = true;
            }
        } else if (strcmp(argv[i], "-inject-key2") == 0 && i + 1 < argc) {
            inject_key2 = (int)strtol(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-inject-board") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_bx, &inject_by) == 2) {
                has_inject_board = true;
            }
        } else if (strcmp(argv[i], "-inject-stroke") == 0 && i + 1 < argc) {
            unsigned long long sm = 900ULL;
            int cnt = sscanf(argv[++i], "%d,%d,%d,%d,%llu", &stroke_x0, &stroke_y0, &stroke_x1, &stroke_y1, &sm);
            if (cnt >= 4) {
                has_inject_stroke = true;
                stroke_start_cycles = sm * 1000000ULL;
            }
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose_mmio = true;
        } else if (strcmp(argv[i], "-gui") == 0) {
            gui_mode = true;
        } else if (strcmp(argv[i], "-auto-cal") == 0) {
            auto_cal = true;
            gui_mode = false;
        } else if (strcmp(argv[i], "-test-mic") == 0) {
            test_mic = true;
            gui_mode = false;
        } else {
            fw_path = argv[i];
        }
    }

    FILE *f = fopen(fw_path, "rb");
    if (!f) { fprintf(stderr, "Failed to open firmware: %s\n", fw_path); return 1; }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize <= 0 || LOAD_POFF + (uint64_t)fsize > JZ_RAM_SIZE) {
        fprintf(stderr, "Invalid firmware size: %ld\n", fsize);
        fclose(f);
        return 1;
    }

    MipsCpu cpu;
    Jz4740Soc soc;
    if (!jz_init(&soc, &cpu, NULL, verbose_mmio)) {
        fprintf(stderr, "Failed to init JZ4740 SoC\n");
        fclose(f);
        return 1;
    }

    size_t nread = fread(soc.ram + LOAD_POFF, 1, (size_t)fsize, f);
    fclose(f);
    fprintf(stderr, "Loaded %zu bytes from %s at 0x%08X\n", nread, fw_path, LOAD_VADDR);

    mips_init(&cpu, LOAD_VADDR);
    cpu.ram      = soc.ram;
    cpu.ram_size = JZ_RAM_SIZE;
    cpu.bus      = &soc;
    cpu.hle_fn   = handle_hle;
    cpu.read8   = jz_read8;
    cpu.read16  = jz_read16;
    cpu.read32  = jz_read32;
    cpu.write8  = jz_write8;
    cpu.write16 = jz_write16;
    cpu.write32 = jz_write32;
    patch_all_hle_hooks(soc.ram);
    preload_bootloader_splash(&soc);

    init_logs();
    jit_init();
    soc.log_fn = log_utf8;
    soc.audio_enabled = gui_mode;
    {
        char hbuf[256];
        snprintf(hbuf, sizeof(hbuf), "[EMU] Loaded %zu bytes from %s at 0x%08X (gui=%d)\n",
                 nread, fw_path, LOAD_VADDR, gui_mode ? 1 : 0);
        log_utf8(hbuf);
    }

    if (test_mic) {
        HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        soc.log_fn = log_utf8;
        int rc = jz_mic_self_test(&soc, 22050, 500);
        close_logs();
        for (int d = 0; d < 4; d++) {
            if (g_disks[d]) fclose(g_disks[d]);
        }
        jit_destroy();
        jz_destroy(&soc);
        if (SUCCEEDED(co_hr)) CoUninitialize();
        return rc;
    }

    bool com_inited = false;
    if (gui_mode) {
        com_inited = SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED));
        timeBeginPeriod(1);
        InitializeCriticalSection(&g_lcd_cs);
        InitializeCriticalSection(&g_input_cs);
        g_input_sync_ready = true;

        g_lcd_front = (uint32_t *)calloc(240u * 320u, 4u);
        BITMAPINFO bmi = {0};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = 240;
        bmi.bmiHeader.biHeight = -320;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_lcd_bmi = bmi;
        if (g_lcd_front) {
            uint32_t w0 = 240, h0 = 320;
            uint64_t nz0 = 0;
            jz_render_fb_bgra(&soc, g_lcd_front, &w0, &h0, &nz0);
        }

        HINSTANCE hInst = GetModuleHandleA(NULL);
        WNDCLASSA wc = {0};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = "BBKT800Emu";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassA(&wc);

        RECT rc = {0, 0, 480, 700};
        DWORD main_style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        AdjustWindowRect(&rc, main_style, FALSE);
        HWND hwnd = CreateWindowExA(0, "BBKT800Emu", "BBK T800 Emulator (240x320)",
                                    main_style | WS_VISIBLE,
                                    CW_USEDEFAULT, CW_USEDEFAULT,
                                    rc.right - rc.left, rc.bottom - rc.top,
                                    NULL, NULL, hInst, NULL);
        g_main_hwnd = hwnd;
        g_keypad_hwnd = create_keypad_window(hInst, hwnd);
        g_board_hwnd = create_board_window(hInst, g_keypad_hwnd ? g_keypad_hwnd : hwnd);
        if (hwnd) SetFocus(hwnd);
        jz_mic_request_permission(&soc);

        EmuThreadCtx emu_ctx = { &cpu, &soc, hwnd };
        HANDLE emu_th = hwnd ? CreateThread(NULL, 0, emu_thread_proc, &emu_ctx, 0, NULL) : NULL;
        if (emu_th) {
            MSG msg;
            while (GetMessageA(&msg, NULL, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            InterlockedExchange(&g_gui_quit, 1);
            WaitForSingleObject(emu_th, INFINITE);
            CloseHandle(emu_th);
        } else {
            InterlockedExchange(&g_gui_quit, 1);
        }

        if (g_board_hwnd)  { DestroyWindow(g_board_hwnd);  g_board_hwnd = NULL; }
        if (g_board_bg_bmp){ DeleteObject(g_board_bg_bmp); g_board_bg_bmp = NULL; }
        if (g_keypad_hwnd) { DestroyWindow(g_keypad_hwnd); g_keypad_hwnd = NULL; }
        g_main_hwnd = NULL;

        EnterCriticalSection(&g_lcd_cs);
        free(g_lcd_front);
        g_lcd_front = NULL;
        LeaveCriticalSection(&g_lcd_cs);

        g_input_sync_ready = false;
        DeleteCriticalSection(&g_lcd_cs);
        DeleteCriticalSection(&g_input_cs);
        timeEndPeriod(1);
    } else {
        while (cpu.cycles < max_steps && !cpu.halted) {
            if (inject_key >= 0 && !inject_key_done && cpu.cycles >= 500000000ULL) {
                inject_key_done = true;
                inject_t800_key(&soc, (uint32_t)inject_key, true, true);
            }
            if (has_inject_board && !inject_board_done && cpu.cycles >= 550000000ULL) {
                inject_board_done = true;
                inject_t800_board(&soc, inject_bx, inject_by);
            }
            if (has_inject_touch) {
                if (inject_touch_stage == 0 && cpu.cycles >= 620000000ULL) {
                    inject_touch_stage = 1;
                    inject_t800_touch(&soc, true, inject_tx, inject_ty);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH] AUTO-INJECT DOWN (%d,%d)\n", inject_tx, inject_ty);
                    log_utf8(tbuf);
                } else if (inject_touch_stage == 1 && cpu.cycles >= 630000000ULL) {
                    inject_touch_stage = 2;
                    inject_t800_touch(&soc, false, inject_tx, inject_ty);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH] AUTO-INJECT UP (%d,%d)\n", inject_tx, inject_ty);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch2) {
                if (inject_touch2_stage == 0 && cpu.cycles >= 720000000ULL) {
                    inject_touch2_stage = 1;
                    inject_t800_touch(&soc, true, inject_tx2, inject_ty2);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH2] AUTO-INJECT DOWN (%d,%d)\n", inject_tx2, inject_ty2);
                    log_utf8(tbuf);
                } else if (inject_touch2_stage == 1 && cpu.cycles >= 730000000ULL) {
                    inject_touch2_stage = 2;
                    inject_t800_touch(&soc, false, inject_tx2, inject_ty2);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH2] AUTO-INJECT UP (%d,%d)\n", inject_tx2, inject_ty2);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch3) {
                if (inject_touch3_stage == 0 && cpu.cycles >= 820000000ULL) {
                    inject_touch3_stage = 1;
                    inject_t800_touch(&soc, true, inject_tx3, inject_ty3);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH3] AUTO-INJECT DOWN (%d,%d)\n", inject_tx3, inject_ty3);
                    log_utf8(tbuf);
                } else if (inject_touch3_stage == 1 && cpu.cycles >= 830000000ULL) {
                    inject_touch3_stage = 2;
                    inject_t800_touch(&soc, false, inject_tx3, inject_ty3);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH3] AUTO-INJECT UP (%d,%d)\n", inject_tx3, inject_ty3);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch4) {
                if (inject_touch4_stage == 0 && cpu.cycles >= 1150000000ULL) {
                    inject_touch4_stage = 1;
                    inject_t800_touch(&soc, true, inject_tx4, inject_ty4);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH4] AUTO-INJECT DOWN (%d,%d)\n", inject_tx4, inject_ty4);
                    log_utf8(tbuf);
                } else if (inject_touch4_stage == 1 && cpu.cycles >= 1160000000ULL) {
                    inject_touch4_stage = 2;
                    inject_t800_touch(&soc, false, inject_tx4, inject_ty4);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH4] AUTO-INJECT UP (%d,%d)\n", inject_tx4, inject_ty4);
                    log_utf8(tbuf);
                }
            }
            if (inject_key2 >= 0 && !inject_key2_done && cpu.cycles >= 1050000000ULL) {
                inject_key2_done = true;
                inject_t800_key(&soc, (uint32_t)inject_key2, true, true);
            }
            if (has_inject_stroke && stroke_step <= 16) {
                uint64_t t_step = stroke_start_cycles + (uint64_t)stroke_step * 500000ULL;
                if (cpu.cycles >= t_step) {
                    if (stroke_step < 16) {
                        int sx = stroke_x0 + (stroke_x1 - stroke_x0) * stroke_step / 15;
                        int sy = stroke_y0 + (stroke_y1 - stroke_y0) * stroke_step / 15;
                        inject_t800_touch(&soc, true, sx, sy);
                        if (stroke_step == 0) {
                            char sbuf[96];
                            snprintf(sbuf, sizeof(sbuf), "[STROKE] START (%d,%d)->(%d,%d)\n",
                                     stroke_x0, stroke_y0, stroke_x1, stroke_y1);
                            log_utf8(sbuf);
                        }
                    } else {
                        inject_t800_touch(&soc, false, stroke_x1, stroke_y1);
                        log_utf8("[STROKE] PEN UP\n");
                    }
                    stroke_step++;
                }
            }
            if (auto_cal) {
                static const int pts[4][2] = {{10, 10}, {230, 10}, {230, 310}, {10, 310}};
                for (int p = 0; p < 4; p++) {
                    uint64_t t_down = 70000000ULL + (uint64_t)p * 12000000ULL;
                    uint64_t t_up   = t_down + 2000000ULL;
                    if (cpu.cycles <= t_down && cpu.cycles + 256 > t_down) {
                        jz_set_touch(&soc, true, pts[p][0], pts[p][1]);
                        char tbuf[128];
                        snprintf(tbuf, sizeof(tbuf), "\n[TOUCH] AUTO DOWN screen=(%d,%d)\n",
                                 pts[p][0], pts[p][1]);
                        log_utf8(tbuf);
                    }
                    if (cpu.cycles <= t_up && cpu.cycles + 256 > t_up) {
                        jz_set_touch(&soc, false, pts[p][0], pts[p][1]);
                        char tbuf[128];
                        snprintf(tbuf, sizeof(tbuf), "[TOUCH] AUTO UP screen=(%d,%d)\n", pts[p][0], pts[p][1]);
                        log_utf8(tbuf);
                    }
                }
            }
            int ran = jit_run_batch(&cpu, 1024);
            if (ran > 0) {
                jz_tick(&soc, (uint32_t)ran);
                mips_check_interrupt(&cpu, jz_get_ip_lines(&soc));
            }
        }
    }

    {
        char fbuf[512];
        snprintf(fbuf, sizeof(fbuf),
                 "\n[EMU] Exit @ %llu cycles (PC=0x%08X, printf=%llu, audio_chunks=%llu, mic_chunks=%llu, dev0 R=%llu W=%llu, dev3 R=%llu W=%llu)\n",
                 (unsigned long long)cpu.cycles, cpu.pc, (unsigned long long)g_printf_calls,
                 (unsigned long long)soc.audio_chunks,
                 (unsigned long long)soc.mic_chunks,
                 (unsigned long long)g_nf_reads[0], (unsigned long long)g_nf_writes[0],
                 (unsigned long long)g_nf_reads[3], (unsigned long long)g_nf_writes[3]);
        log_utf8(fbuf);
    }
    close_logs();
    for (int d = 0; d < 4; d++) {
        if (g_disks[d]) fclose(g_disks[d]);
    }

    fprintf(stderr, "\n=== CPU State @ %llu cycles (halted=%d, wait=%d, udelay_skips=%llu, printf_calls=%llu, audio_chunks=%llu, mic_chunks=%llu) ===\n",
            (unsigned long long)cpu.cycles, cpu.halted, cpu.wait_idle,
            (unsigned long long)g_udelay_skips, (unsigned long long)g_printf_calls,
            (unsigned long long)soc.audio_chunks, (unsigned long long)soc.mic_chunks);
    fprintf(stderr, "Disk I/O: dev0(A:) R=%llu W=%llu | dev1(res) R=%llu W=%llu | dev2(hide) R=%llu W=%llu | dev3 R=%llu W=%llu\n",
            (unsigned long long)g_nf_reads[0], (unsigned long long)g_nf_writes[0],
            (unsigned long long)g_nf_reads[1], (unsigned long long)g_nf_writes[1],
            (unsigned long long)g_nf_reads[2], (unsigned long long)g_nf_writes[2],
            (unsigned long long)g_nf_reads[3], (unsigned long long)g_nf_writes[3]);
    fprintf(stderr, "PC=0x%08X RA=0x%08X SP=0x%08X GP=0x%08X\n",
            cpu.pc, cpu.gpr[31], cpu.gpr[29], cpu.gpr[28]);
    fprintf(stderr, "Status=0x%08X Cause=0x%08X EPC=0x%08X\n",
            cpu.cp0[12][0], cpu.cp0[13][0], cpu.cp0[14][0]);

    jz_print_summary(&soc);
    if (fb_path) jz_dump_fb_bmp(&soc, fb_path);
    jit_destroy();
    jz_destroy(&soc);
    if (com_inited) CoUninitialize();
    return 0;
}
