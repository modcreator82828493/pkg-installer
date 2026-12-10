// PKG Installer for PS Vita
// - scans all drives for .pkg files
// - downloads .pkg files from a URL into ux0:pkg/
// - copy / delete found files
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/ctrl.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <vita2d.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <strings.h>

#define MAX_ENTRIES 1024
#define PKG_DIR "ux0:pkg"
#define ROWS 13

#define COL_BG     RGBA8(20, 28, 48, 255)
#define COL_TEXT   RGBA8(235, 235, 235, 255)
#define COL_DIM    RGBA8(150, 160, 180, 255)
#define COL_SEL    RGBA8(60, 110, 200, 255)
#define COL_OK     RGBA8(90, 210, 130, 255)
#define COL_ERR    RGBA8(240, 100, 100, 255)
#define COL_PANEL  RGBA8(35, 45, 75, 255)

typedef struct {
    char path[384];
    uint64_t size;
} Entry;

static Entry entries[MAX_ENTRIES];
static int entry_count = 0;
static int sel = 0, scroll = 0;
static char msg[256] = "Press TRIANGLE to scan for PKG files";
static uint32_t msg_color = COL_DIM;

static vita2d_pgf *pgf;
static SceCtrlData pad, old_pad;
static int net_ready = 0;
static char scan_current[384] = "";
static int scan_dirs = 0;

static char netmem[1024 * 1024];
static unsigned char io_buf[64 * 1024];

static void set_msg(uint32_t color, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_msg(uint32_t color, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg_color = color;
}

static void text(int x, int y, uint32_t color, float scale, const char *s) {
    vita2d_pgf_draw_text(pgf, x, y, color, scale, s);
}

static void fmt_size(uint64_t sz, char *out, size_t n) {
    if (sz >= (1ULL << 30))
        snprintf(out, n, "%.2f GB", sz / (double)(1ULL << 30));
    else if (sz >= (1ULL << 20))
        snprintf(out, n, "%.1f MB", sz / (double)(1ULL << 20));
    else
        snprintf(out, n, "%.1f KB", sz / 1024.0);
}

static void draw_header(const char *title) {
    vita2d_draw_rectangle(0, 0, 960, 54, COL_PANEL);
    text(20, 36, COL_TEXT, 1.4f, title);
}

static void draw_progress_screen(const char *title, const char *line1, const char *line2,
                                 float frac) {
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header(title);
    text(30, 140, COL_TEXT, 1.1f, line1);
    text(30, 180, COL_DIM, 1.0f, line2);
    if (frac >= 0.0f) {
        vita2d_draw_rectangle(30, 230, 900, 30, COL_PANEL);
        vita2d_draw_rectangle(30, 230, (int)(900 * frac), 30, COL_OK);
    }
    text(30, 520, COL_DIM, 1.0f, "CIRCLE: cancel");
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static int cancel_pressed(void) {
    SceCtrlData p;
    sceCtrlPeekBufferPositive(0, &p, 1);
    return (p.buttons & SCE_CTRL_CIRCLE) != 0;
}

// ---------------------------------------------------------------- scanning
static int has_pkg_ext(const char *name) {
    size_t l = strlen(name);
    return l > 4 && strcasecmp(name + l - 4, ".pkg") == 0;
}

static int skip_dir(const char *p) {
    static const char *skip[] = {"ux0:/app", "ux0:/appmeta", "ux0:/patch", "ux0:/addcont",
                                 "ux0:/user", "ux0:/license", "ux0:/shared", "ux0:/cache",
                                 "ux0:/temp", "ux0:/tmp", "ux0:/pspemu/PSP/GAME", NULL};
    for (int i = 0; skip[i]; i++)
        if (strcmp(p, skip[i]) == 0) return 1;
    return 0;
}

static int scan_cancel = 0;

static void scan_dir(const char *dir, int depth) {
    if (depth > 12 || entry_count >= MAX_ENTRIES || scan_cancel) return;
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;

    strncpy(scan_current, dir, sizeof(scan_current) - 1);
    if ((++scan_dirs % 15) == 0) {
        char l2[64];
        snprintf(l2, sizeof(l2), "Found: %d", entry_count);
        draw_progress_screen("Scanning...", scan_current, l2, -1.0f);
        if (cancel_pressed()) scan_cancel = 1;
    }

    SceIoDirent e;
    for (;;) {
        memset(&e, 0, sizeof(e));
        if (sceIoDread(d, &e) <= 0) break;
        if (entry_count >= MAX_ENTRIES || scan_cancel) break;
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", dir, e.d_name);
        if (SCE_S_ISDIR(e.d_stat.st_mode)) {
            if (!skip_dir(full)) scan_dir(full, depth + 1);
        } else if (has_pkg_ext(e.d_name)) {
            strncpy(entries[entry_count].path, full, sizeof(entries[0].path) - 1);
            entries[entry_count].path[sizeof(entries[0].path) - 1] = 0;
            entries[entry_count].size = (uint64_t)e.d_stat.st_size;
            entry_count++;
        }
    }
    sceIoDclose(d);
}

static void do_scan(void) {
    static const char *roots[] = {"ux0:", "uma0:", "imc0:", "xmc0:", NULL};
    entry_count = 0;
    sel = scroll = 0;
    scan_cancel = 0;
    scan_dirs = 0;
    for (int i = 0; roots[i]; i++) scan_dir(roots[i], 0);
    if (scan_cancel)
        set_msg(COL_DIM, "Scan cancelled. Found %d PKG file(s)", entry_count);
    else
        set_msg(entry_count ? COL_OK : COL_ERR, "Scan done. Found %d PKG file(s)", entry_count);
}

// ---------------------------------------------------------------- file ops
static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void copy_to_pkg_dir(int idx) {
    char dst[512];
    snprintf(dst, sizeof(dst), "%s/%s", PKG_DIR, base_name(entries[idx].path));
    if (strcmp(dst, entries[idx].path) == 0) {
        set_msg(COL_DIM, "File is already in %s", PKG_DIR);
        return;
    }
    sceIoMkdir(PKG_DIR, 0777);
    SceUID in = sceIoOpen(entries[idx].path, SCE_O_RDONLY, 0);
    if (in < 0) { set_msg(COL_ERR, "Cannot open source file"); return; }
    SceUID out = sceIoOpen(dst, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (out < 0) { sceIoClose(in); set_msg(COL_ERR, "Cannot create %s", dst); return; }

    uint64_t total = entries[idx].size, done = 0;
    int n, ok = 1;
    while ((n = sceIoRead(in, io_buf, sizeof(io_buf))) > 0) {
        if (sceIoWrite(out, io_buf, n) != n) { ok = 0; break; }
        done += n;
        char l2[64];
        snprintf(l2, sizeof(l2), "%llu / %llu MB", (unsigned long long)(done >> 20),
                 (unsigned long long)(total >> 20));
        draw_progress_screen("Copying...", base_name(entries[idx].path), l2,
                             total ? (float)done / (float)total : 0.0f);
        if (cancel_pressed()) { ok = 0; break; }
    }
    sceIoClose(in);
    sceIoClose(out);
    if (ok && n >= 0) {
        set_msg(COL_OK, "Copied to %s", dst);
    } else {
        sceIoRemove(dst);
        set_msg(COL_ERR, "Copy failed or cancelled");
    }
}

static void delete_entry(int idx) {
    if (sceIoRemove(entries[idx].path) >= 0) {
        set_msg(COL_OK, "Deleted %s", base_name(entries[idx].path));
        for (int i = idx; i < entry_count - 1; i++) entries[i] = entries[i + 1];
        entry_count--;
        if (sel >= entry_count) sel = entry_count ? entry_count - 1 : 0;
    } else {
        set_msg(COL_ERR, "Delete failed");
    }
}

// ---------------------------------------------------------------- IME
static int ime_get_text(const char *title, const char *initial, char *out, int outlen) {
    static SceWChar16 input[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
    static SceWChar16 init16[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
    SceWChar16 title16[64];
    memset(input, 0, sizeof(input));
    memset(init16, 0, sizeof(init16));
    memset(title16, 0, sizeof(title16));
    for (int i = 0; title[i] && i < 63; i++) title16[i] = (SceWChar16)title[i];
    for (int i = 0; initial[i] && i < 1000; i++) init16[i] = (SceWChar16)initial[i];

    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.supportedLanguages = 0x0001FFFF;
    p.languagesForced = 0;
    p.type = 0;
    p.option = 0;
    p.textBoxMode = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    p.dialogMode = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    p.title = title16;
    p.maxTextLength = 1000;
    p.initialText = init16;
    p.inputTextBuffer = input;

    if (sceImeDialogInit(&p) < 0) return 0;
    while (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        vita2d_start_drawing();
        vita2d_clear_screen();
        vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
        vita2d_end_drawing();
        vita2d_common_dialog_update();
        vita2d_swap_buffers();
    }
    SceImeDialogResult res;
    memset(&res, 0, sizeof(res));
    sceImeDialogGetResult(&res);
    int ok = (res.button == SCE_IME_DIALOG_BUTTON_ENTER);
    if (ok) {
        int i = 0;
        for (; input[i] && i < outlen - 1; i++) out[i] = (input[i] < 128) ? (char)input[i] : '?';
        out[i] = 0;
    }
    sceImeDialogTerm();
    return ok && out[0];
}

// ---------------------------------------------------------------- network
static int init_net(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    SceNetInitParam np;
    np.memory = netmem;
    np.size = sizeof(netmem);
    np.flags = 0;
    int r = sceNetInit(&np);
    if (r < 0 && r != (int)0x80410110) return r; // already initialized is fine
    sceNetCtlInit();
    sceSslInit(300 * 1024);
    r = sceHttpInit(40 * 1024);
    if (r < 0 && r != (int)0x80431100) return r;
    // Vita root certificates are old: do not verify the server certificate
    sceHttpsDisableOption(SCE_HTTPS_FLAG_SERVER_VERIFY | SCE_HTTPS_FLAG_CN_CHECK |
                          SCE_HTTPS_FLAG_NOT_AFTER_CHECK | SCE_HTTPS_FLAG_NOT_BEFORE_CHECK |
                          SCE_HTTPS_FLAG_KNOWN_CA_CHECK);
    net_ready = 1;
    return 0;
}

static void filename_from_url(const char *url, char *out, size_t n) {
    char tmp[256];
    const char *q = strpbrk(url, "?#");
    size_t len = q ? (size_t)(q - url) : strlen(url);
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, url, len);
    tmp[len] = 0;
    const char *s = strrchr(tmp, '/');
    s = s ? s + 1 : tmp;
    if (!*s || strchr(s, ':')) s = "download.pkg";
    snprintf(out, n, "%s", s);
    // sanitize
    for (char *c = out; *c; c++)
        if (*c == '\\' || *c == ':' || *c == '*' || *c == '?' || *c == '"' || *c == '<' ||
            *c == '>' || *c == '|' || *c == '%')
            *c = '_';
    if (!has_pkg_ext(out)) {
        size_t l = strlen(out);
        if (l + 5 < n) strcat(out, ".pkg");
    }
}

static void download_url(const char *url) {
    if (!net_ready) {
        int r = init_net();
        if (r < 0) { set_msg(COL_ERR, "Network init failed: 0x%08X", (unsigned)r); return; }
    }
    char name[200], dst[300];
    filename_from_url(url, name, sizeof(name));
    sceIoMkdir(PKG_DIR, 0777);
    snprintf(dst, sizeof(dst), "%s/%s", PKG_DIR, name);

    draw_progress_screen("Downloading...", name, "Connecting...", -1.0f);

    int tpl = sceHttpCreateTemplate("PKGInstaller/1.0", 2 /* HTTP 1.1 */, 1);
    if (tpl < 0) { set_msg(COL_ERR, "HTTP template error: 0x%08X", (unsigned)tpl); return; }
    sceHttpSetAutoRedirect(tpl, 1);
    int conn = sceHttpCreateConnectionWithURL(tpl, url, 1);
    if (conn < 0) {
        sceHttpDeleteTemplate(tpl);
        set_msg(COL_ERR, "Connection error: 0x%08X", (unsigned)conn);
        return;
    }
    int req = sceHttpCreateRequestWithURL(conn, SCE_HTTP_METHOD_GET, url, 0);
    if (req < 0) {
        sceHttpDeleteConnection(conn);
        sceHttpDeleteTemplate(tpl);
        set_msg(COL_ERR, "Request error: 0x%08X", (unsigned)req);
        return;
    }

    int ok = 0;
    SceUID fd = -1;
    int r = sceHttpSendRequest(req, NULL, 0);
    if (r < 0) {
        set_msg(COL_ERR, "Send failed: 0x%08X (is Wi-Fi on?)", (unsigned)r);
        goto cleanup;
    }
    int status = 0;
    sceHttpGetStatusCode(req, &status);
    if (status != 200) {
        set_msg(COL_ERR, "Server answered HTTP %d", status);
        goto cleanup;
    }
    unsigned long long total = 0;
    sceHttpGetResponseContentLength(req, &total);

    fd = sceIoOpen(dst, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) { set_msg(COL_ERR, "Cannot create %s", dst); goto cleanup; }

    unsigned long long done = 0;
    int cancelled = 0, werr = 0;
    uint64_t last_draw = 0;
    for (;;) {
        int n = sceHttpReadData(req, io_buf, sizeof(io_buf));
        if (n < 0) { werr = 1; break; }
        if (n == 0) break;
        if (sceIoWrite(fd, io_buf, n) != n) { werr = 1; break; }
        done += n;
        uint64_t now = sceKernelGetProcessTimeWide();
        if (now - last_draw > 150000) {
            last_draw = now;
            char l2[96], l1[64];
            fmt_size(done, l1, sizeof(l1));
            if (total) {
                char t[32];
                fmt_size(total, t, sizeof(t));
                snprintf(l2, sizeof(l2), "%s / %s", l1, t);
            } else {
                snprintf(l2, sizeof(l2), "%s", l1);
            }
            draw_progress_screen("Downloading...", name, l2,
                                 total ? (float)done / (float)total : -1.0f);
            if (cancel_pressed()) { cancelled = 1; break; }
        }
    }
    if (cancelled) {
        set_msg(COL_DIM, "Download cancelled");
    } else if (werr || (total && done != total)) {
        set_msg(COL_ERR, "Download failed (connection lost or disk full)");
    } else {
        char sz[32];
        fmt_size(done, sz, sizeof(sz));
        set_msg(COL_OK, "Saved %s (%s) to %s", name, sz, PKG_DIR);
        ok = 1;
    }

cleanup:
    if (fd >= 0) sceIoClose(fd);
    if (fd >= 0 && !ok) sceIoRemove(dst);
    sceHttpDeleteRequest(req);
    sceHttpDeleteConnection(conn);
    sceHttpDeleteTemplate(tpl);
    if (ok) do_scan();
}

// ---------------------------------------------------------------- UI
static void draw_list(int menu_open, int menu_sel) {
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header("PKG Installer");

    char cnt[48];
    snprintf(cnt, sizeof(cnt), "%d file(s)", entry_count);
    text(800, 36, COL_DIM, 1.0f, cnt);

    if (entry_count == 0) {
        text(30, 140, COL_DIM, 1.1f, "No PKG files in the list.");
        text(30, 175, COL_DIM, 1.0f, "TRIANGLE - scan memory card / USB for .pkg");
        text(30, 205, COL_DIM, 1.0f, "SQUARE   - download a .pkg from a link");
    }

    for (int i = 0; i < ROWS; i++) {
        int idx = scroll + i;
        if (idx >= entry_count) break;
        int y = 70 + i * 32;
        if (idx == sel) vita2d_draw_rectangle(10, y, 940, 30, COL_SEL);
        char sz[32];
        fmt_size(entries[idx].size, sz, sizeof(sz));
        char line[300];
        snprintf(line, sizeof(line), "%s", entries[idx].path);
        size_t l = strlen(line);
        if (l > 62) memmove(line + 3, line + l - 59, 60), memcpy(line, "...", 3);
        text(20, y + 22, COL_TEXT, 0.95f, line);
        text(850, y + 22, COL_TEXT, 0.95f, sz);
    }

    vita2d_draw_rectangle(0, 494, 960, 50, COL_PANEL);
    text(20, 516, msg_color, 0.95f, msg);
    text(20, 538, COL_DIM, 0.8f,
         "TRIANGLE: scan   SQUARE: download   CROSS: actions   START: exit");

    if (menu_open) {
        vita2d_draw_rectangle(280, 170, 400, 170, COL_PANEL);
        static const char *items[] = {"Copy to ux0:pkg", "Delete file", "Cancel"};
        for (int i = 0; i < 3; i++) {
            int y = 190 + i * 45;
            if (i == menu_sel) vita2d_draw_rectangle(290, y, 380, 38, COL_SEL);
            text(310, y + 27, COL_TEXT, 1.1f, items[i]);
        }
    }
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

#define PRESSED(b) ((pad.buttons & (b)) && !(old_pad.buttons & (b)))

int main(void) {
    vita2d_init();
    vita2d_set_clear_color(COL_BG);
    pgf = vita2d_load_default_pgf();
    memset(&pad, 0, sizeof(pad));
    memset(&old_pad, 0, sizeof(old_pad));
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);

    int menu_open = 0, menu_sel = 0;

    for (;;) {
        old_pad = pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);

        if (menu_open) {
            if (PRESSED(SCE_CTRL_UP) && menu_sel > 0) menu_sel--;
            if (PRESSED(SCE_CTRL_DOWN) && menu_sel < 2) menu_sel++;
            if (PRESSED(SCE_CTRL_CIRCLE)) menu_open = 0;
            if (PRESSED(SCE_CTRL_CROSS)) {
                menu_open = 0;
                if (menu_sel == 0) copy_to_pkg_dir(sel);
                else if (menu_sel == 1) delete_entry(sel);
            }
        } else {
            if (PRESSED(SCE_CTRL_START)) break;
            if (PRESSED(SCE_CTRL_DOWN) && sel < entry_count - 1) sel++;
            if (PRESSED(SCE_CTRL_UP) && sel > 0) sel--;
            if (PRESSED(SCE_CTRL_RTRIGGER)) sel = (sel + ROWS < entry_count) ? sel + ROWS : entry_count - 1;
            if (PRESSED(SCE_CTRL_LTRIGGER)) sel = (sel - ROWS > 0) ? sel - ROWS : 0;
            if (sel < 0) sel = 0;
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + ROWS) scroll = sel - ROWS + 1;

            if (PRESSED(SCE_CTRL_TRIANGLE)) do_scan();
            if (PRESSED(SCE_CTRL_CROSS) && entry_count > 0) { menu_open = 1; menu_sel = 0; }
            if (PRESSED(SCE_CTRL_SQUARE)) {
                char url[1024];
                if (ime_get_text("Enter link to .pkg file", "http://", url, sizeof(url)))
                    download_url(url);
                memset(&pad, 0, sizeof(pad));
                memset(&old_pad, 0, sizeof(old_pad));
            }
        }

        draw_list(menu_open, menu_sel);
    }

    vita2d_free_pgf(pgf);
    vita2d_fini();
    sceKernelExitProcess(0);
    return 0;
}
