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
#define ROWS 13

#define COL_BG     RGBA8(238, 241, 246, 255)
#define COL_TEXT   RGBA8(35, 40, 50, 255)
#define COL_DIM    RGBA8(115, 122, 135, 255)
#define COL_SEL    RGBA8(190, 218, 250, 255)
#define COL_OK     RGBA8(30, 150, 80, 255)
#define COL_ERR    RGBA8(210, 50, 50, 255)
#define COL_PANEL  RGBA8(255, 255, 255, 255)
#define COL_HEAD   RGBA8(40, 100, 190, 255)
#define COL_LINE   RGBA8(205, 210, 220, 255)
#define COL_WHITE  RGBA8(255, 255, 255, 255)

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

// ---- settings
#define NDL 5
static const char *dl_dirs[NDL] = {"ux0:pkg", "ux0:data/pkg", "uma0:pkg", "imc0:pkg", "xmc0:pkg"};
static const char *root_names[4] = {"ux0:", "uma0:", "imc0:", "xmc0:"};
static struct { int dl; int roots[4]; int skip; } cfg = {0, {1, 1, 1, 1}, 1};
#define DL_DIR (dl_dirs[cfg.dl])
#define CFG_PATH "ux0:data/pkginstaller.cfg"
#define DEFAULT_URL "http://zeus.dl.playstation.net/cdn/EP9000/PCSF00021_00/ohwddojAiGJfOyvcUFrwkRIpDgYCINWGbvModKrNehyaAnwvKRdjIFtXjZpqjKIO.pkg"
static char link_url[512] = DEFAULT_URL;

static void cfg_save(void) {
    sceIoMkdir("ux0:data", 0777);
    FILE *f = fopen(CFG_PATH, "w");
    if (!f) return;
    fprintf(f, "%d %d %d %d %d %d\n", cfg.dl, cfg.roots[0], cfg.roots[1], cfg.roots[2],
            cfg.roots[3], cfg.skip);
    fprintf(f, "%s\n", link_url);
    fclose(f);
}

static void cfg_load(void) {
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    int a[6];
    if (fscanf(f, "%d %d %d %d %d %d", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6 &&
        a[0] >= 0 && a[0] < NDL) {
        cfg.dl = a[0];
        for (int i = 0; i < 4; i++) cfg.roots[i] = a[i + 1] ? 1 : 0;
        cfg.skip = a[5] ? 1 : 0;
        char rest[16], line[512];
        if (fgets(rest, sizeof(rest), f) && fgets(line, sizeof(line), f)) {
            size_t n = strlen(line);
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
            if (n > 0) snprintf(link_url, sizeof(link_url), "%s", line);
        }
    }
    fclose(f);
}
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
    vita2d_draw_rectangle(0, 0, 960, 54, COL_HEAD);
    text(20, 36, COL_WHITE, 1.4f, title);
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
    if (!cfg.skip) return 0;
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
    entry_count = 0;
    sel = scroll = 0;
    scan_cancel = 0;
    scan_dirs = 0;
    for (int i = 0; i < 4; i++)
        if (cfg.roots[i]) scan_dir(root_names[i], 0);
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
    snprintf(dst, sizeof(dst), "%s/%s", DL_DIR, base_name(entries[idx].path));
    if (strcmp(dst, entries[idx].path) == 0) {
        set_msg(COL_DIM, "File is already in %s", DL_DIR);
        return;
    }
    sceIoMkdir(DL_DIR, 0777);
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
    sceIoMkdir(DL_DIR, 0777);
    snprintf(dst, sizeof(dst), "%s/%s", DL_DIR, name);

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
        set_msg(COL_OK, "Saved %s (%s) to %s", name, sz, DL_DIR);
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
typedef enum { SCR_MAIN, SCR_LIST, SCR_SETTINGS, SCR_ABOUT, SCR_LINK, SCR_KB } Screen;

static void draw_rows(const char *title, const char **labels, const char **values, int n, int sel,
                      const char *hint) {
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header(title);
    for (int i = 0; i < n; i++) {
        int y = 70 + i * 52;
        if (i == sel) vita2d_draw_rectangle(0, y, 960, 50, COL_SEL);
        vita2d_draw_rectangle(30, y + 50, 900, 1, COL_LINE);
        text(40, y + 34, COL_TEXT, 1.2f, labels[i]);
        if (values && values[i] && values[i][0]) {
            int w = vita2d_pgf_text_width(pgf, 1.1f, values[i]);
            text(920 - w, y + 33, COL_DIM, 1.1f, values[i]);
        }
    }
    vita2d_draw_rectangle(0, 494, 960, 50, COL_PANEL);
    text(20, 516, msg_color, 0.95f, msg);
    text(20, 538, COL_DIM, 0.8f, hint);
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static void draw_about(void) {
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header("About");
    text(40, 120, COL_TEXT, 1.3f, "PKG Installer 1.0");
    text(40, 165, COL_DIM, 1.0f, "Finds .pkg files on all drives and downloads");
    text(40, 195, COL_DIM, 1.0f, "new ones from a link to the folder chosen in Settings.");
    char l[128];
    snprintf(l, sizeof(l), "Download folder: %s", DL_DIR);
    text(40, 245, COL_TEXT, 1.0f, l);
    text(40, 520, COL_DIM, 0.9f, "CIRCLE: back");
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static void draw_list(int menu_open, int menu_sel) {
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header("PKG Files");

    char cnt[48];
    snprintf(cnt, sizeof(cnt), "%d file(s)", entry_count);
    text(800, 36, COL_WHITE, 1.0f, cnt);

    if (entry_count == 0) {
        text(30, 140, COL_DIM, 1.1f, "No PKG files in the list.");
        text(30, 175, COL_DIM, 1.0f, "TRIANGLE - scan drives for .pkg");
        text(30, 205, COL_DIM, 1.0f, "SQUARE   - download a .pkg from a link");
    }

    for (int i = 0; i < ROWS; i++) {
        int idx = scroll + i;
        if (idx >= entry_count) break;
        int y = 70 + i * 32;
        if (idx == sel) vita2d_draw_rectangle(0, y, 960, 30, COL_SEL);
        char sz[32];
        fmt_size(entries[idx].size, sz, sizeof(sz));
        char line[300];
        snprintf(line, sizeof(line), "%s", entries[idx].path);
        size_t l = strlen(line);
        if (l > 62) { memmove(line + 3, line + l - 59, 60); memcpy(line, "...", 3); }
        text(20, y + 22, COL_TEXT, 0.95f, line);
        text(850, y + 22, COL_TEXT, 0.95f, sz);
    }

    vita2d_draw_rectangle(0, 494, 960, 50, COL_PANEL);
    text(20, 516, msg_color, 0.95f, msg);
    text(20, 538, COL_DIM, 0.8f, "TRIANGLE: scan   SQUARE: download   CROSS: actions   CIRCLE: back");

    if (menu_open) {
        vita2d_draw_rectangle(276, 166, 408, 178, COL_HEAD);
        vita2d_draw_rectangle(280, 170, 400, 170, COL_PANEL);
        static const char *items[] = {"Copy to download folder", "Delete file", "Cancel"};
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

static const char *kb_rows[5] = {"abcdefghijklmno", "pqrstuvwxyz-_.~", "ABCDEFGHIJKLMNO",
                                 "PQRSTUVWXYZ:/?#", "0123456789=&%+@"};

static void draw_wrapped(int x, int y, uint32_t col, float sc, const char *s, int per, int maxl) {
    int n = (int)strlen(s);
    char buf[128];
    for (int l = 0; l < maxl && l * per <= n; l++) {
        int c = n - l * per;
        if (c > per) c = per;
        if (c > 120) c = 120;
        memcpy(buf, s + l * per, c);
        buf[c] = 0;
        text(x, y + l * 22, col, sc, buf);
    }
}

static void draw_link(int sel) {
    static const char *labels[3] = {"Start download", "Edit link", "Reset link to default"};
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header("Download from link");
    for (int i = 0; i < 3; i++) {
        int y = 70 + i * 52;
        if (i == sel) vita2d_draw_rectangle(0, y, 960, 50, COL_SEL);
        vita2d_draw_rectangle(30, y + 50, 900, 1, COL_LINE);
        text(40, y + 34, COL_TEXT, 1.2f, labels[i]);
    }
    vita2d_draw_rectangle(30, 250, 900, 190, COL_PANEL);
    text(45, 278, COL_DIM, 0.95f, "Current link:");
    draw_wrapped(45, 306, COL_TEXT, 0.9f, link_url, 75, 6);
    char l[96];
    snprintf(l, sizeof(l), "Saves to: %s", DL_DIR);
    text(45, 460, COL_DIM, 0.95f, l);
    vita2d_draw_rectangle(0, 494, 960, 50, COL_PANEL);
    text(20, 516, msg_color, 0.95f, msg);
    text(20, 538, COL_DIM, 0.8f, "CROSS: select   CIRCLE: back");
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static void draw_kb(int kr, int kc) {
    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s_", link_url);
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, 960, 544, COL_BG);
    draw_header("Edit link");
    vita2d_draw_rectangle(30, 64, 900, 124, COL_PANEL);
    draw_wrapped(42, 88, COL_TEXT, 0.9f, tmp, 75, 5);
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 15; c++) {
            int x = 45 + c * 58, y = 205 + r * 50;
            vita2d_draw_rectangle(x, y, 54, 44, (r == kr && c == kc) ? COL_SEL : COL_PANEL);
            char b[2] = {kb_rows[r][c], 0};
            text(x + 18, y + 31, COL_TEXT, 1.2f, b);
        }
    }
    vita2d_draw_rectangle(0, 494, 960, 50, COL_PANEL);
    text(20, 516, COL_DIM, 0.9f, "CROSS: type   SQUARE: delete   TRIANGLE: clear all");
    text(20, 538, COL_DIM, 0.8f, "CIRCLE: done (saves the link)");
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

int main(void) {
    vita2d_init();
    vita2d_set_clear_color(COL_BG);
    pgf = vita2d_load_default_pgf();
    memset(&pad, 0, sizeof(pad));
    memset(&old_pad, 0, sizeof(old_pad));
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    cfg_load();
    set_msg(COL_DIM, "Ready");

    Screen scr = SCR_MAIN;
    int main_sel = 0, set_sel = 0, link_sel = 0, kr = 0, kc = 0;
    int menu_open = 0, menu_sel = 0;
    char v_main[4][96], v_set[8][96];
    const char *l_main[4] = {"Download from link", "PKG Files", "Settings", "About"};
    const char *l_set[7] = {"Download folder", "Scan memory card (ux0:)", "Scan uma0:",
                            "Scan imc0:", "Scan xmc0:", "Skip system folders",
                            "Restore defaults"};
    const char *pv_main[4], *pv_set[7];

    for (;;) {
        old_pad = pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (PRESSED(SCE_CTRL_START)) break;

        if (scr == SCR_MAIN) {
            if (PRESSED(SCE_CTRL_UP) && main_sel > 0) main_sel--;
            if (PRESSED(SCE_CTRL_DOWN) && main_sel < 3) main_sel++;
            if (PRESSED(SCE_CTRL_CIRCLE)) break;
            if (PRESSED(SCE_CTRL_CROSS)) {
                if (main_sel == 0) { scr = SCR_LINK; link_sel = 0; }
                else if (main_sel == 1) scr = SCR_LIST;
                else if (main_sel == 2) scr = SCR_SETTINGS;
                else scr = SCR_ABOUT;
            }
            snprintf(v_main[0], 96, "%s", DL_DIR);
            snprintf(v_main[1], 96, "%d", entry_count);
            v_main[2][0] = v_main[3][0] = 0;
            for (int i = 0; i < 4; i++) pv_main[i] = v_main[i];
            draw_rows("PKG Installer", l_main, pv_main, 4, main_sel,
                      "CROSS: select   CIRCLE / START: exit");
        } else if (scr == SCR_SETTINGS) {
            int dir = 0;
            if (PRESSED(SCE_CTRL_UP) && set_sel > 0) set_sel--;
            if (PRESSED(SCE_CTRL_DOWN) && set_sel < 6) set_sel++;
            if (PRESSED(SCE_CTRL_LEFT)) dir = -1;
            if (PRESSED(SCE_CTRL_RIGHT) || PRESSED(SCE_CTRL_CROSS)) dir = 1;
            if (PRESSED(SCE_CTRL_CIRCLE)) { cfg_save(); scr = SCR_MAIN; }
            if (dir) {
                if (set_sel == 0) cfg.dl = (cfg.dl + dir + NDL) % NDL;
                else if (set_sel >= 1 && set_sel <= 4) cfg.roots[set_sel - 1] ^= 1;
                else if (set_sel == 5) cfg.skip ^= 1;
                else if (set_sel == 6) {
                    cfg.dl = 0; cfg.skip = 1;
                    for (int i = 0; i < 4; i++) cfg.roots[i] = 1;
                    set_msg(COL_OK, "Defaults restored");
                }
                cfg_save();
            }
            snprintf(v_set[0], 96, "%s", DL_DIR);
            for (int i = 0; i < 4; i++) snprintf(v_set[i + 1], 96, "%s", cfg.roots[i] ? "On" : "Off");
            snprintf(v_set[5], 96, "%s", cfg.skip ? "On" : "Off");
            v_set[6][0] = 0;
            for (int i = 0; i < 7; i++) pv_set[i] = v_set[i];
            draw_rows("Settings", l_set, pv_set, 7, set_sel,
                      "CROSS / LEFT / RIGHT: change   CIRCLE: back");
        } else if (scr == SCR_LINK) {
            if (PRESSED(SCE_CTRL_UP) && link_sel > 0) link_sel--;
            if (PRESSED(SCE_CTRL_DOWN) && link_sel < 2) link_sel++;
            if (PRESSED(SCE_CTRL_CIRCLE)) scr = SCR_MAIN;
            if (PRESSED(SCE_CTRL_CROSS)) {
                if (link_sel == 0) {
                    download_url(link_url);
                    memset(&pad, 0, sizeof(pad));
                    memset(&old_pad, 0, sizeof(old_pad));
                } else if (link_sel == 1) {
                    scr = SCR_KB;
                } else {
                    snprintf(link_url, sizeof(link_url), "%s", DEFAULT_URL);
                    cfg_save();
                    set_msg(COL_OK, "Link reset to default");
                }
            }
            draw_link(link_sel);
        } else if (scr == SCR_KB) {
            int len = (int)strlen(link_url);
            if (PRESSED(SCE_CTRL_LEFT)) kc = (kc + 14) % 15;
            if (PRESSED(SCE_CTRL_RIGHT)) kc = (kc + 1) % 15;
            if (PRESSED(SCE_CTRL_UP) && kr > 0) kr--;
            if (PRESSED(SCE_CTRL_DOWN) && kr < 4) kr++;
            if (PRESSED(SCE_CTRL_CROSS) && len < (int)sizeof(link_url) - 2) {
                link_url[len] = kb_rows[kr][kc];
                link_url[len + 1] = 0;
            }
            if (PRESSED(SCE_CTRL_SQUARE) && len > 0) link_url[len - 1] = 0;
            if (PRESSED(SCE_CTRL_TRIANGLE)) link_url[0] = 0;
            if (PRESSED(SCE_CTRL_CIRCLE)) { cfg_save(); scr = SCR_LINK; }
            draw_kb(kr, kc);
        } else if (scr == SCR_ABOUT) {
            if (PRESSED(SCE_CTRL_CIRCLE) || PRESSED(SCE_CTRL_CROSS)) scr = SCR_MAIN;
            draw_about();
        } else { // SCR_LIST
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
                if (PRESSED(SCE_CTRL_CIRCLE)) scr = SCR_MAIN;
                if (PRESSED(SCE_CTRL_DOWN) && sel < entry_count - 1) sel++;
                if (PRESSED(SCE_CTRL_UP) && sel > 0) sel--;
                if (PRESSED(SCE_CTRL_RTRIGGER)) sel = (sel + ROWS < entry_count) ? sel + ROWS : entry_count - 1;
                if (PRESSED(SCE_CTRL_LTRIGGER)) sel = (sel - ROWS > 0) ? sel - ROWS : 0;
                if (sel < 0) sel = 0;
                if (sel < scroll) scroll = sel;
                if (sel >= scroll + ROWS) scroll = sel - ROWS + 1;
                if (PRESSED(SCE_CTRL_TRIANGLE)) do_scan();
                if (PRESSED(SCE_CTRL_CROSS) && entry_count > 0) { menu_open = 1; menu_sel = 0; }
                if (PRESSED(SCE_CTRL_SQUARE)) { scr = SCR_LINK; link_sel = 0; }
            }
            draw_list(menu_open, menu_sel);
        }
    }

    vita2d_free_pgf(pgf);
    vita2d_fini();
    sceKernelExitProcess(0);
    return 0;
}
