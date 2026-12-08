/* heroswap - replace the iDrive "My Vehicle" hero picture from a USB stick, and put the stock one back.
 *
 * NBT Evo (ID5/ID6) keeps one hero per chassis code:
 *   <ro>/<brand>/<theme>/assetDB/Domains/Main/Heroes/hero_myvehicle_<CHASSIS>/<name>.png  (+ widget.pbw)
 * <name> differs per chassis (id6hero_f36.png, id6_main_g30_hero.png); widget.pbw refers to it, so we replace
 * the PNG under its own name and never touch widget.pbw. Stock heroes are 378x243, 8-bit RGBA.
 *
 * USB stick layout (folder NBTHero in the stick's root):
 *   hero_F36.png         installs for chassis F36 (every brand/theme that has it)
 *   hero_ALL.png         installs for every chassis (when you do not know the coded one)
 *   backup/              written by us: stock copies + stock.txt (second copy of the HU backup)
 *   heroswap.log         log of the last run
 *
 * Website (docs/online-install.md): the online App Installer delivers a data package "HeroImage" through Deck
 * (Approve on the iDrive screen) -> <Plugins>/HeroImage/NBTHero/hero_<CHASSIS>.png. No .manifest, so the HMI
 * ignores the folder. <state>/web.done keeps a signature of the last applied one, so status can tell a new
 * website picture. Restore prefers the stick (its backup copy).
 * Nothing is written into the HeroImage folder (Deck owns it): backups stay on the HU.
 *
 * The iDrive screen (heroswap_app.cpp) keeps the two sources apart:
 *   install --web         the website picture, only while it is new ("Install from website" button)
 *   install --file NAME   one picture the user picked from the stick's list ("Install from USB" screen),
 *                         written for the chassis in its name only (hero_ALL.png = every chassis)
 *   install               (command line) a new website picture, else every picture on the stick
 *   preview --web | --file NAME   no writes: <state>/before.png (the hero now on the HU for that chassis) and
 *                         <state>/after.png (the new picture) for the "now / new" screen, plus a few ui lines
 * status also writes <state>/web.txt (new website picture name, empty if none) and <state>/usb.txt (the stick's
 * hero_*.png names, one per line) for the screen.
 *
 * Safety (same invariant as nbtevo_assets.py): stock copy saved on the HU (/var/opt/heroswap/stock) AND on the
 * stick before the first write, verified by read-back; the system partition is remounted rw only for the
 * writes and put back the way it was; each write goes to a temp file, is read back, renamed over the asset and
 * read back again. A stock copy is taken once and never overwritten by a later install.
 *
 * Commands:  heroswap status | install [--web | --file NAME] | preview --web | --file NAME | restore
 *            [--dry-run] [--root DIR] [--state DIR] [--usb DIR] [--inbox DIR]
 * Env (tests): HEROSWAP_MOUNT_RW / HEROSWAP_MOUNT_RO = shell commands for the remount.
 * Output for the HMI plugin: <state>/ui.txt (a few short lines), <state>/state.txt (running | ok | error).
 */
#include "qnxmini.h"

#define HS_VERSION   "1.3.2"
#define HERO_W       378
#define HERO_H       243
#define MAX_PNG      (4 * 1024 * 1024)
#define MAX_TARGETS  600
#define MAX_UI       8
#define MAX_FILES    16
#define PATHN        512

typedef struct {
    char brand[32], theme[32], chassis[16];
    char dir[PATHN];       /* .../Heroes/hero_myvehicle_<chassis> */
    char png[PATHN];       /* dir/<name>.png */
    char name[96];         /* <name>.png */
} Target;

typedef struct {
    char brand[32], theme[32], chassis[16], name[96];
    long size;
    uint32_t crc;
} StockEntry;

static struct {
    const char *root_override, *state, *usb_override, *inbox_override;
    const char *pick;      /* install --file NAME: one picture from the stick */
    int want_web;          /* install --web: the website picture only */
    int dry;
    char root[PATHN];
    char usb[PATHN];       /* stick root that has NBTHero/, "" if none */
    int log_fd;
    char ui[MAX_UI][128];
    int ui_n;
    int remounted;         /* we switched the system partition to rw */
    int usb_backup_failed; /* stick read-only / full: backups kept on the HU only */
    int from_web;          /* G.usb is the website's HeroImage folder, not a stick */
    char web[PATHN];       /* HeroImage folder with NBTHero/, "" if none */
    uint32_t web_sig;      /* signature of its pictures */
    int web_new;           /* not applied yet */
    int errors;
} G;

static Target T[MAX_TARGETS];
static int T_n;
static StockEntry S[MAX_TARGETS];
static int S_n;

/* ---------------------------------------------------------------------------------------------------------- */
static void out(int fd, const char *s) { if (fd >= 0) write(fd, s, strlen(s)); }

static void logf_(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    buf[n] = 0;
    out(1, buf);
    out(G.log_fd, buf);
}

static void ui(const char *fmt, ...) {
    if (G.ui_n >= MAX_UI) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(G.ui[G.ui_n], sizeof G.ui[0], fmt, ap);
    va_end(ap);
    logf_("UI: %s", G.ui[G.ui_n]);
    G.ui_n++;
}

static void pjoin(char *dst, size_t n, const char *a, const char *b) { snprintf(dst, n, "%s/%s", a, b); }

static int is_dir(const char *p) {
    DIR *d = opendir(p);
    if (!d) return 0;
    closedir(d);
    return 1;
}

static int exists(const char *p) { return access(p, F_OK) == 0; }

static int ieq_suffix(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) {
        char c = s[a - b + i], d = suf[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (d >= 'A' && d <= 'Z') d = (char)(d + 32);
        if (c != d) return 0;
    }
    return 1;
}

static void upper(char *s) { for (; *s; s++) if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32); }

static void copyz(char *dst, size_t n, const char *src) {
    size_t i = 0;
    for (; src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = 0;
}

static uint32_t crc32(const unsigned char *p, long n) {
    uint32_t c = 0xFFFFFFFFu;
    for (long i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* hex -> uint32 without strtol: QNX/ARM long is 32 bit and strtol saturates values >= 0x80000000 */
static uint32_t parse_hex32(const char *p) {
    uint32_t v = 0;
    for (; *p; p++) {
        int d = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
        if (d < 0) break;
        v = (v << 4) | (uint32_t)d;
    }
    return v;
}

/* ---- files ----------------------------------------------------------------------------------------------- */
static int read_all(const char *path, unsigned char **buf, long *len) {
    *buf = 0;
    *len = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz < 0 || sz > MAX_PNG) { close(fd); return -2; }
    lseek(fd, 0, SEEK_SET);
    unsigned char *b = (unsigned char *)malloc((size_t)sz + 1);
    if (!b) { close(fd); return -3; }
    long got = 0;
    while (got < sz) {
        ssize_t r = read(fd, b + got, (size_t)(sz - got));
        if (r <= 0) break;
        got += r;
    }
    close(fd);
    if (got != sz) { free(b); return -4; }
    *buf = b;
    *len = got;
    return 0;
}

static int same_content(const char *path, const unsigned char *buf, long len) {
    unsigned char *b;
    long n;
    if (read_all(path, &b, &n) != 0) return 0;
    int ok = n == len && memcmp(b, buf, (size_t)len) == 0;
    free(b);
    return ok;
}

static int write_plain(const char *path, const unsigned char *buf, long len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd < 0) return -1;
    long put = 0;
    while (put < len) {
        ssize_t w = write(fd, buf + put, (size_t)(len - put));
        if (w <= 0) { close(fd); return -2; }
        put += w;
    }
    fsync(fd);
    if (close(fd) != 0) return -3;
    return 0;
}

/* temp file next to the target -> read back -> rename over it -> read back again */
static int write_verified(const char *path, const unsigned char *buf, long len) {
    char tmp[PATHN];
    const char *slash = strrchr(path, '/');
    if (!slash) return -10;
    snprintf(tmp, sizeof tmp, "%.*s/.%s.hs_tmp", (int)(slash - path), path, slash + 1);
    if (write_plain(tmp, buf, len) != 0) { unlink(tmp); logf_("  write failed: %s", tmp); return -1; }
    if (!same_content(tmp, buf, len)) { unlink(tmp); logf_("  read-back mismatch: %s", tmp); return -2; }
    if (rename(tmp, path) != 0) {
        unlink(path);                                   /* some file systems refuse to rename over a file */
        if (rename(tmp, path) != 0) { unlink(tmp); logf_("  rename failed: %s", path); return -3; }
    }
    sync();
    if (!same_content(path, buf, len)) { logf_("  verify failed after rename: %s", path); return -4; }
    return 0;
}

static void mkdirs(const char *path) {
    char p[PATHN];
    copyz(p, sizeof p, path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') { *s = 0; mkdir(p, 0775); *s = '/'; }
    }
    mkdir(p, 0775);
}

/* ---- PNG ------------------------------------------------------------------------------------------------- */
static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* 0 = ok; otherwise writes a short reason */
static int check_png(const unsigned char *b, long n, char *why, size_t whyn, int need_hero_size) {
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 45 || memcmp(b, sig, 8) != 0) { snprintf(why, whyn, "not a PNG"); return 1; }
    if (memcmp(b + 12, "IHDR", 4) != 0) { snprintf(why, whyn, "PNG without IHDR"); return 1; }
    uint32_t w = be32(b + 16), h = be32(b + 20);
    int depth = b[24], ctype = b[25];
    if (memcmp(b + n - 8, "IEND", 4) != 0) { snprintf(why, whyn, "truncated PNG"); return 1; }
    if (need_hero_size && (w != HERO_W || h != HERO_H)) {
        snprintf(why, whyn, "size %ux%u, need %dx%d", (unsigned)w, (unsigned)h, HERO_W, HERO_H);
        return 1;
    }
    if (ctype != 6 && ctype != 4) { snprintf(why, whyn, "no alpha, need RGBA"); return 1; }
    if (depth != 8) { snprintf(why, whyn, "bit depth %d, need 8", depth); return 1; }
    return 0;
}

/* ---- discovery ------------------------------------------------------------------------------------------- */
static int heroes_dir(char *dst, size_t n, const char *root, const char *brand, const char *theme) {
    snprintf(dst, n, "%s/%s/%s/assetDB/Domains/Main/Heroes", root, brand, theme);
    return is_dir(dst);
}

static void scan_targets(void) {
    T_n = 0;
    DIR *db = opendir(G.root);
    if (!db) return;
    void *eb;
    while ((eb = readdir(db))) {
        char brand[32];
        copyz(brand, sizeof brand, qm_dirent_name(eb));
        if (brand[0] == '.') continue;
        char bdir[PATHN];
        pjoin(bdir, sizeof bdir, G.root, brand);
        DIR *dt = opendir(bdir);
        if (!dt) continue;
        void *et;
        while ((et = readdir(dt))) {
            char theme[32], hdir[PATHN];
            copyz(theme, sizeof theme, qm_dirent_name(et));
            if (theme[0] == '.' || !heroes_dir(hdir, sizeof hdir, G.root, brand, theme)) continue;
            DIR *dh = opendir(hdir);
            if (!dh) continue;
            void *eh;
            while ((eh = readdir(dh)) && T_n < MAX_TARGETS) {
                const char *nm = qm_dirent_name(eh);
                if (strncmp(nm, "hero_myvehicle_", 15) != 0) continue;
                Target *t = &T[T_n];
                memset(t, 0, sizeof *t);
                copyz(t->brand, sizeof t->brand, brand);
                copyz(t->theme, sizeof t->theme, theme);
                copyz(t->chassis, sizeof t->chassis, nm + 15);
                upper(t->chassis);
                pjoin(t->dir, sizeof t->dir, hdir, nm);
                DIR *dc = opendir(t->dir);
                if (!dc) continue;                      /* a flat file (older layout): not supported */
                void *ec;
                while ((ec = readdir(dc))) {
                    const char *f = qm_dirent_name(ec);
                    if (f[0] != '.' && ieq_suffix(f, ".png")) {
                        copyz(t->name, sizeof t->name, f);
                        pjoin(t->png, sizeof t->png, t->dir, f);
                        break;
                    }
                }
                closedir(dc);
                if (t->png[0]) T_n++;
            }
            closedir(dh);
        }
        closedir(dt);
    }
    closedir(db);
}

static int find_root(void) {
    static const char *roots[] = {"/opt/hmi/ID5/data/ro", "/fs/sda0/opt/hmi/ID5/data/ro", 0};
    if (G.root_override) {
        copyz(G.root, sizeof G.root, G.root_override);
        return is_dir(G.root);
    }
    for (int i = 0; roots[i]; i++) {
        copyz(G.root, sizeof G.root, roots[i]);
        scan_targets();
        if (T_n > 0) return 1;
    }
    return 0;
}

static int find_stick(void) {
    static const char *sticks[] = {"/fs/usb0", "/fs/usb1", "/fs/usb2", "/fs/usb3", "/fs/usb0_0", "/fs/usb1_0",
                                   "/fs/usb2_0", "/fs/usb3_0", 0};
    char p[PATHN];
    G.usb[0] = 0;
    if (G.usb_override) {
        pjoin(p, sizeof p, G.usb_override, "NBTHero");
        if (is_dir(p)) copyz(G.usb, sizeof G.usb, G.usb_override);
        return G.usb[0] != 0;
    }
    for (int i = 0; sticks[i]; i++) {
        pjoin(p, sizeof p, sticks[i], "NBTHero");
        if (is_dir(p)) { copyz(G.usb, sizeof G.usb, sticks[i]); return 1; }
    }
    return 0;
}

static int isxdigit_(int c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f'); }

/* signature of the hero_*.png files in dir/NBTHero (order independent); 0 = none */
static uint32_t pictures_sig(const char *dir) {
    char nbt[PATHN], f[PATHN];
    snprintf(nbt, sizeof nbt, "%s/NBTHero", dir);
    uint32_t sig = 0;
    DIR *dd = opendir(nbt);
    if (!dd) return 0;
    void *e;
    while ((e = readdir(dd))) {
        const char *n = qm_dirent_name(e);
        if (n[0] == '.' || strncmp(n, "hero_", 5) || !ieq_suffix(n, ".png")) continue;
        unsigned char *b;
        long len;
        pjoin(f, sizeof f, nbt, n);
        if (read_all(f, &b, &len) != 0) continue;
        sig += crc32(b, len) ^ crc32((const unsigned char *)n, (long)strlen(n)) ^ (uint32_t)len;
        if (!sig) sig = 1;
        free(b);
    }
    closedir(dd);
    return sig;
}

static void find_web(void) {
    static const char *dirs[] = {"/var/opt/hmi/data/ID5/Plugins/HeroImage", "/opt/hmi/ID5/data/rw/Plugins/HeroImage",
                                 "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/HeroImage", 0};
    char p[PATHN];
    G.web[0] = 0;
    G.web_sig = 0;
    G.web_new = 0;
    for (int i = 0; G.inbox_override ? i < 1 : dirs[i] != 0; i++) {
        const char *d = G.inbox_override ? G.inbox_override : dirs[i];
        pjoin(p, sizeof p, d, "NBTHero");
        if (is_dir(p)) { copyz(G.web, sizeof G.web, d); break; }
    }
    if (!G.web[0] || !(G.web_sig = pictures_sig(G.web))) { G.web[0] = 0; return; }
    unsigned char *b;
    long n;
    uint32_t done = 0;
    pjoin(p, sizeof p, G.state, "web.done");
    if (read_all(p, &b, &n) == 0) { b[n] = 0; for (long i = 0; i < n && isxdigit_(b[i]); i++) done = done * 16 + (uint32_t)(b[i] <= '9' ? b[i] - '0' : (b[i] | 32) - 'a' + 10); free(b); }
    G.web_new = done != G.web_sig;
}

/* source for this command. status / restore / install --file: the stick (status reports the website on its
 * own); install --web: the website folder; plain install: a new website picture, else the stick, else the
 * website folder */
static int find_usb(const char *cmd) {
    int stick = find_stick();
    find_web();
    G.from_web = 0;
    int web = 0;
    if ((!strcmp(cmd, "install") || !strcmp(cmd, "preview")) && !G.pick) web = G.want_web ? 1 : (G.web[0] && (G.web_new || !stick));
    if (web) {
        copyz(G.usb, sizeof G.usb, G.web);              /* "" when there is no website folder */
        G.from_web = 1;
    }
    return G.usb[0] != 0;
}

static int hero_name(const char *f) { return f[0] != '.' && strncmp(f, "hero_", 5) == 0 && ieq_suffix(f, ".png") && strlen(f) > 9; }

/* hero_*.png names in dir/NBTHero, sorted; returns the count */
static int list_pictures(const char *dir, char names[][96], int max) {
    char d[PATHN];
    snprintf(d, sizeof d, "%s/NBTHero", dir);
    int n = 0;
    DIR *dd = opendir(d);
    if (!dd) return 0;
    void *e;
    while ((e = readdir(dd)) && n < max) {
        const char *f = qm_dirent_name(e);
        if (hero_name(f) && strlen(f) < 96) copyz(names[n++], 96, f);
    }
    closedir(dd);
    for (int i = 1; i < n; i++)                          /* insertion sort: a stable list on the screen */
        for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            char t[96];
            copyz(t, sizeof t, names[j]);
            copyz(names[j], 96, names[j - 1]);
            copyz(names[j - 1], 96, t);
        }
    return n;
}

/* ---- stock manifest (HU: <state>/stock/stock.txt, stick: NBTHero/backup/stock.txt) ------------------------- */
static void stock_flat(char *dst, size_t n, const char *brand, const char *theme, const char *chassis, const char *name) {
    snprintf(dst, n, "%s_%s_%s__%s", brand, theme, chassis, name);
}

static int next_tok(char **p, char *dst, size_t n) {
    while (**p == ' ' || **p == '\t') (*p)++;
    if (!**p || **p == '\n' || **p == '\r') return 0;
    size_t i = 0;
    while (**p && **p != ' ' && **p != '\t' && **p != '\n' && **p != '\r') {
        if (i + 1 < n) dst[i++] = **p;
        (*p)++;
    }
    dst[i] = 0;
    return 1;
}

static void load_manifest(const char *path) {
    S_n = 0;
    unsigned char *b;
    long n;
    if (read_all(path, &b, &n) != 0) return;
    b[n] = 0;
    char *p = (char *)b;
    while (*p && S_n < MAX_TARGETS) {
        StockEntry e;
        char sz[24], crc[24];
        memset(&e, 0, sizeof e);
        if (next_tok(&p, e.brand, sizeof e.brand) && next_tok(&p, e.theme, sizeof e.theme) &&
            next_tok(&p, e.chassis, sizeof e.chassis) && next_tok(&p, e.name, sizeof e.name) &&
            next_tok(&p, sz, sizeof sz) && next_tok(&p, crc, sizeof crc)) {
            e.size = strtol(sz, 0, 10);
            e.crc = parse_hex32(crc);
            if (e.size > 0) S[S_n++] = e;
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    free(b);
}

static int save_manifest(const char *path) {
    static char buf[MAX_TARGETS * 200];
    long n = 0;
    for (int i = 0; i < S_n; i++)
        n += snprintf(buf + n, sizeof buf - (size_t)n, "%s %s %s %s %ld %08x\n", S[i].brand, S[i].theme,
                      S[i].chassis, S[i].name, S[i].size, (unsigned)S[i].crc);
    return write_verified(path, (const unsigned char *)buf, n);
}

static StockEntry *stock_find(const Target *t) {
    for (int i = 0; i < S_n; i++)
        if (!strcmp(S[i].brand, t->brand) && !strcmp(S[i].theme, t->theme) && !strcmp(S[i].chassis, t->chassis))
            return &S[i];
    return 0;
}

static void hu_paths(char *stockdir, size_t n1, char *manifest, size_t n2) {
    snprintf(stockdir, n1, "%s/stock", G.state);
    snprintf(manifest, n2, "%s/stock/stock.txt", G.state);
}

/* ---- remount --------------------------------------------------------------------------------------------- */
static int writable(const char *path) {
    int fd = open(path, O_WRONLY);                     /* no O_TRUNC: does not touch the file */
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int make_rw(const char *probe) {
    if (writable(probe)) return 1;
    const char *cmd = getenv("HEROSWAP_MOUNT_RW");
    static const char *cmds[] = {"mount -uw /fs/sda0", "mount -uw qnx6 /fs/sda0", "mount -o remount,rw /fs/sda0", 0};
    for (int i = 0; cmd ? i < 1 : cmds[i] != 0; i++) {
        const char *c = cmd ? cmd : cmds[i];
        logf_("remount rw: %s", c);
        system(c);
        if (writable(probe)) { G.remounted = 1; return 1; }
    }
    return 0;
}

static void restore_mount(const char *probe) {
    if (!G.remounted) return;
    sync();
    const char *cmd = getenv("HEROSWAP_MOUNT_RO");
    static const char *cmds[] = {"mount -ur /fs/sda0", "mount -ur qnx6 /fs/sda0", "mount -o remount,ro /fs/sda0", 0};
    for (int i = 0; cmd ? i < 1 : cmds[i] != 0; i++) {
        const char *c = cmd ? cmd : cmds[i];
        logf_("remount ro: %s", c);
        system(c);
        if (!writable(probe)) { G.remounted = 0; return; }
    }
    logf_("WARNING: system partition still writable");
    ui("WARNING: still rw - reboot the HU");
}

/* ---- backup of one target (HU + stick), only if not taken yet --------------------------------------------- */
static int backup_target(const Target *t, int need_usb) {
    char stockdir[PATHN], manifest[PATHN], flat[256], path[PATHN];
    hu_paths(stockdir, sizeof stockdir, manifest, sizeof manifest);
    StockEntry *have = stock_find(t);
    stock_flat(flat, sizeof flat, t->brand, t->theme, t->chassis, t->name);

    unsigned char *b;
    long n;
    if (have) {                                          /* stock copy exists: make sure the stick has it too */
        if (need_usb) {
            snprintf(path, sizeof path, "%s/NBTHero/backup/%s", G.usb, flat);
            if (!exists(path)) {
                char hu[PATHN];
                pjoin(hu, sizeof hu, stockdir, flat);
                if (read_all(hu, &b, &n) == 0) {
                    if (!G.dry && write_verified(path, b, n) != 0) G.usb_backup_failed = 1;
                    free(b);
                }
            }
        }
        return 0;
    }
    if (read_all(t->png, &b, &n) != 0) { logf_("cannot read %s", t->png); return -1; }
    char why[96];
    if (check_png(b, n, why, sizeof why, 0) != 0) logf_("note: current %s: %s", t->png, why);
    StockEntry e;
    memset(&e, 0, sizeof e);
    copyz(e.brand, sizeof e.brand, t->brand);
    copyz(e.theme, sizeof e.theme, t->theme);
    copyz(e.chassis, sizeof e.chassis, t->chassis);
    copyz(e.name, sizeof e.name, t->name);
    e.size = n;
    e.crc = crc32(b, n);
    int rc = 0;
    if (G.dry) {
        logf_("[dry-run] would back up %s (%ld bytes)", t->png, n);
    } else {
        pjoin(path, sizeof path, stockdir, flat);
        if (write_verified(path, b, n) != 0) { logf_("HU backup failed: %s", path); rc = -1; }
        if (!rc && need_usb) {
            snprintf(path, sizeof path, "%s/NBTHero/backup/%s", G.usb, flat);
            if (write_verified(path, b, n) != 0) {      /* the HU copy is the one that counts; the stick copy is extra */
                logf_("USB backup failed (stick read-only?): %s", path);
                G.usb_backup_failed = 1;
                need_usb = 0;
            }
        }
    }
    free(b);
    if (rc) return rc;
    S[S_n++] = e;
    if (!G.dry) {
        if (save_manifest(manifest) != 0) { S_n--; logf_("cannot save %s", manifest); return -1; }
        if (need_usb) {
            snprintf(path, sizeof path, "%s/NBTHero/backup/stock.txt", G.usb);
            if (save_manifest(path) != 0) { logf_("cannot save %s (USB copy skipped)", path); G.usb_backup_failed = 1; }
        }
    }
    logf_("backed up %s/%s %s (%ld bytes, crc %08x)", t->brand, t->theme, t->chassis, e.size, (unsigned)e.crc);
    return 0;
}

/* ---- commands -------------------------------------------------------------------------------------------- */
static int cmd_status(void) {
    char stockdir[PATHN], manifest[PATHN];
    hu_paths(stockdir, sizeof stockdir, manifest, sizeof manifest);
    load_manifest(manifest);
    int custom = 0;
    char list[128] = "";
    for (int i = 0; i < S_n; i++) {
        for (int k = 0; k < T_n; k++) {
            Target *t = &T[k];
            if (strcmp(t->brand, S[i].brand) || strcmp(t->theme, S[i].theme) || strcmp(t->chassis, S[i].chassis)) continue;
            unsigned char *b;
            long n;
            if (read_all(t->png, &b, &n) == 0) {
                if (!(n == S[i].size && crc32(b, n) == S[i].crc)) {
                    custom++;
                    if (!strstr(list, t->chassis) && strlen(list) + strlen(t->chassis) + 2 < sizeof list) {
                        size_t l = strlen(list);
                        snprintf(list + l, sizeof list - l, "%s%s", l ? " " : "", t->chassis);
                    }
                }
                free(b);
            }
        }
    }
    if (custom) ui("Custom hero: %s", list);
    else ui("All heroes are stock");
    ui("Stock backups on HU: %d", S_n);

    static char names[MAX_FILES][96];
    char txt[MAX_FILES * 100], p[PATHN];
    long n = 0;
    if (G.web[0] && G.web_new) {                         /* the screen shows "Install from website" for this */
        int k = list_pictures(G.web, names, MAX_FILES);
        for (int i = 0; i < k; i++) n += snprintf(txt + n, sizeof txt - (size_t)n, "%s%s", i ? " " : "", names[i]);
        if (k) ui("Website: %s (new)", txt);
        n += snprintf(txt + n, sizeof txt - (size_t)n, "%s", k ? "\n" : "");
    }
    txt[n] = 0;
    pjoin(p, sizeof p, G.state, "web.txt");
    write_plain(p, (const unsigned char *)txt, n);

    n = 0;
    txt[0] = 0;
    if (G.usb[0]) {
        int k = list_pictures(G.usb, names, MAX_FILES);
        for (int i = 0; i < k; i++) n += snprintf(txt + n, sizeof txt - (size_t)n, "%s\n", names[i]);
        if (k) ui("USB: %d picture%s", k, k == 1 ? "" : "s");
        else ui("USB: no hero_<CHASSIS>.png");
    } else {
        ui("No USB stick with NBTHero folder");
    }
    pjoin(p, sizeof p, G.state, "usb.txt");
    write_plain(p, (const unsigned char *)txt, n);
    return 0;
}

/* Chassis in a hero_<X>.png name, upper case ("ALL" for every chassis). */
static void chassis_of(const char *file, char *dst, size_t n) {
    copyz(dst, n, file + 5);
    size_t l = strlen(dst);
    if (l >= 4) dst[l - 4] = 0;
    upper(dst);
}

/* The target shown as "now": brand bmw first (most cars), then whatever the HU has. */
static Target *preview_target(const char *chassis) {
    int all = !strcmp(chassis, "ALL");
    Target *best = 0;
    for (int k = 0; k < T_n; k++) {
        Target *t = &T[k];
        if (!all && strcmp(t->chassis, chassis)) continue;
        if (!best) best = t;
        if (!strcmp(t->brand, "bmw") && strcmp(best->brand, "bmw")) best = t;
    }
    return best;
}

static int cmd_preview(void) {
    char p[PATHN];
    pjoin(p, sizeof p, G.state, "before.png");
    unlink(p);
    pjoin(p, sizeof p, G.state, "after.png");
    unlink(p);
    if (G.want_web && !G.usb[0]) { ui("No picture from the website"); return 1; }
    if (!G.usb[0]) { ui("No USB stick with NBTHero folder"); return 1; }
    static char files[MAX_FILES][96];
    int nf = list_pictures(G.usb, files, MAX_FILES), pick = -1;
    for (int i = 0; i < nf; i++) if (!G.pick || !strcmp(files[i], G.pick)) { pick = i; break; }
    if (pick < 0) { ui(G.pick ? "%.20s: not on USB" : "No picture in NBTHero/", G.pick); return 1; }
    char chassis[32], src[PATHN], why[96];
    chassis_of(files[pick], chassis, sizeof chassis);
    snprintf(src, sizeof src, "%s/NBTHero/%s", G.usb, files[pick]);
    unsigned char *img;
    long n;
    if (read_all(src, &img, &n) != 0) { ui("%s: cannot read", files[pick]); return 1; }
    int bad = check_png(img, n, why, sizeof why, 1) != 0;
    if (!bad) {
        pjoin(p, sizeof p, G.state, "after.png");
        write_plain(p, img, n);
    }
    int all = !strcmp(chassis, "ALL"), count = 0, same = 0;
    for (int k = 0; k < T_n; k++) {
        if (!all && strcmp(T[k].chassis, chassis)) continue;
        count++;
        if (!bad && same_content(T[k].png, img, n)) same++;
    }
    free(img);
    Target *t = preview_target(chassis);
    if (t) {
        unsigned char *b;
        long bn;
        if (read_all(t->png, &b, &bn) == 0) {
            pjoin(p, sizeof p, G.state, "before.png");
            write_plain(p, b, bn);
            free(b);
        }
        char stockdir[PATHN], manifest[PATHN];
        hu_paths(stockdir, sizeof stockdir, manifest, sizeof manifest);
        load_manifest(manifest);
        StockEntry *e = stock_find(t);
        int stock = 1;
        if (e && read_all(t->png, &b, &bn) == 0) { stock = bn == e->size && crc32(b, bn) == e->crc; free(b); }
        ui("Now: %s %s (%s)", t->chassis, t->brand, stock ? "stock" : "custom");
    }
    if (bad) { ui("%s: %s", chassis, why); return 1; }
    if (!count) { ui("No chassis %s on this HU", chassis); return 1; }
    ui("New: %s", files[pick]);
    if (same == count) ui("Already installed");
    else if (all) ui("Will change every car: %d files", count - same);
    else ui("Will change %s: %d file%s", chassis, count - same, count - same == 1 ? "" : "s");
    return 0;
}

static int cmd_install(void) {
    char stockdir[PATHN], manifest[PATHN];
    hu_paths(stockdir, sizeof stockdir, manifest, sizeof manifest);
    if (G.want_web && !G.usb[0]) { ui("No picture from the website"); return 1; }
    if (G.want_web && !G.web_new) { ui("Website picture already installed"); return 1; }
    if (!G.usb[0]) { ui(G.pick ? "No USB stick with NBTHero folder" : "No picture on USB or the website"); return 1; }
    char nbt[PATHN];
    snprintf(nbt, sizeof nbt, "%s/NBTHero", G.usb);
    load_manifest(manifest);
    if (S_n == 0 && !G.from_web) {                      /* HU backup lost (e.g. /var wiped): reuse the stick's */
        char um[PATHN];
        snprintf(um, sizeof um, "%s/backup/stock.txt", nbt);
        load_manifest(um);
        if (S_n) logf_("using stock manifest from the stick (%d entries)", S_n);
        S_n = 0;                                        /* but HU copies must be re-made: start clean */
    }
    if (!G.dry) {
        mkdirs(stockdir);
        if (!G.from_web) {
            char ub[PATHN];
            snprintf(ub, sizeof ub, "%s/backup", nbt);
            mkdir(ub, 0775);
        }
    }

    /* collect hero_<X>.png files from the stick / website folder (or the one picked) */
    static char files[MAX_FILES][96];
    int nf = list_pictures(G.usb, files, MAX_FILES);
    if (G.pick) {
        int found = 0;
        for (int i = 0; i < nf; i++) if (!strcmp(files[i], G.pick)) found = 1;
        if (!found) { ui("%.20s: not on USB", G.pick); return 1; }
        copyz(files[0], 96, G.pick);
        nf = 1;
    }
    if (!nf) { ui("No NBTHero/hero_<CHASSIS>.png"); return 1; }

    int installed = 0, failed = 0;
    char done_list[96] = "";
    for (int i = 0; i < nf; i++) {
        char chassis[32], src[PATHN], why[96];
        copyz(chassis, sizeof chassis, files[i] + 5);
        chassis[strlen(chassis) - 4] = 0;                /* drop .png */
        upper(chassis);
        pjoin(src, sizeof src, nbt, files[i]);
        unsigned char *img;
        long n;
        if (read_all(src, &img, &n) != 0) { ui("%s: cannot read", files[i]); failed++; continue; }
        if (check_png(img, n, why, sizeof why, 1) != 0) { ui("%s: %s", chassis, why); free(img); failed++; continue; }
        int all = !strcmp(chassis, "ALL"), hits = 0;
        for (int k = 0; k < T_n; k++) {
            Target *t = &T[k];
            if (!all && strcmp(t->chassis, chassis)) continue;
            if (all) {                                   /* a specific file wins over hero_ALL */
                int specific = 0;
                for (int j = 0; j < nf; j++) {
                    char c2[32];
                    copyz(c2, sizeof c2, files[j] + 5);
                    c2[strlen(c2) - 4] = 0;
                    upper(c2);
                    if (!strcmp(c2, t->chassis)) specific = 1;
                }
                if (specific) continue;
            }
            hits++;
            if (same_content(t->png, img, n)) { logf_("%s/%s %s already has this picture", t->brand, t->theme, t->chassis); continue; }
            if (backup_target(t, !G.from_web) != 0) { ui("Backup failed, %s untouched", t->chassis); failed++; continue; }
            if (G.dry) { logf_("[dry-run] would write %s (%ld bytes)", t->png, n); installed++; continue; }
            if (!make_rw(t->png)) { ui("Cannot remount system partition rw"); failed++; free(img); goto out; }
            if (write_verified(t->png, img, n) != 0) {
                failed++;
                logf_("write failed for %s, putting stock back", t->png);
                char flat[256], hu[PATHN];
                stock_flat(flat, sizeof flat, t->brand, t->theme, t->chassis, t->name);
                pjoin(hu, sizeof hu, stockdir, flat);
                unsigned char *sb;
                long sn;
                if (read_all(hu, &sb, &sn) == 0) { write_verified(t->png, sb, sn); free(sb); }
                continue;
            }
            installed++;
            logf_("installed %s -> %s", files[i], t->png);
        }
        free(img);
        if (!hits) { ui("No chassis %s on this HU", chassis); failed++; }
        else if (strlen(done_list) + strlen(chassis) + 2 < sizeof done_list) {
            size_t l = strlen(done_list);
            snprintf(done_list + l, sizeof done_list - l, "%s%s", l ? " " : "", chassis);
        }
    }
out:
    if (T_n) restore_mount(T[0].png);
    if (installed) {
        ui("%sInstalled %s (%d file%s)", G.dry ? "[dry-run] " : "", done_list, installed, installed == 1 ? "" : "s");
        if (!G.dry) ui("Reboot HU: hold volume knob ~30 s");
    } else if (!failed) {
        ui("Picture already installed");
    }
    if (G.usb_backup_failed && !G.dry) ui("USB read-only: backup on HU only");
    if (G.from_web && !failed && !G.dry) {             /* applied: the stick wins again until a new upload */
        char p[PATHN], sig[16];
        pjoin(p, sizeof p, G.state, "web.done");
        snprintf(sig, sizeof sig, "%08x\n", (unsigned)G.web_sig);
        write_plain(p, (const unsigned char *)sig, (long)strlen(sig));
    }
    if (failed) ui("%d problem(s), see log", failed);
    return failed ? 1 : 0;
}

static int cmd_restore(void) {
    char stockdir[PATHN], manifest[PATHN];
    hu_paths(stockdir, sizeof stockdir, manifest, sizeof manifest);
    load_manifest(manifest);
    int from_usb = 0;
    if (S_n == 0 && G.usb[0]) {
        char um[PATHN];
        snprintf(um, sizeof um, "%s/NBTHero/backup/stock.txt", G.usb);
        load_manifest(um);
        from_usb = S_n > 0;
    }
    if (S_n == 0) { ui("No stock backup found (HU or USB)"); return 1; }
    int restored = 0, failed = 0, same = 0;
    for (int i = 0; i < S_n; i++) {
        StockEntry *e = &S[i];
        Target *t = 0;
        for (int k = 0; k < T_n; k++)
            if (!strcmp(T[k].brand, e->brand) && !strcmp(T[k].theme, e->theme) && !strcmp(T[k].chassis, e->chassis)) t = &T[k];
        if (!t) { logf_("%s/%s %s: not on this HU any more", e->brand, e->theme, e->chassis); continue; }
        char flat[256], src[PATHN];
        stock_flat(flat, sizeof flat, e->brand, e->theme, e->chassis, e->name);
        if (from_usb) snprintf(src, sizeof src, "%s/NBTHero/backup/%s", G.usb, flat);
        else pjoin(src, sizeof src, stockdir, flat);
        unsigned char *b;
        long n;
        int ok = read_all(src, &b, &n) == 0;
        if (!ok) logf_("%s: cannot read", src);
        if (ok && (n != e->size || crc32(b, n) != e->crc)) {
            logf_("%s: %ld bytes crc %08x, manifest %ld crc %08x", src, n, (unsigned)crc32(b, n), e->size, (unsigned)e->crc);
            free(b);
            ok = 0;
        }
        if (!ok && !from_usb && G.usb[0]) {               /* HU copy damaged: try the stick's copy */
            snprintf(src, sizeof src, "%s/NBTHero/backup/%s", G.usb, flat);
            ok = read_all(src, &b, &n) == 0;
            if (ok && (n != e->size || crc32(b, n) != e->crc)) { free(b); ok = 0; }
        }
        if (!ok) { ui("%s backup damaged - skipped", e->chassis); failed++; continue; }
        if (same_content(t->png, b, n)) { same++; free(b); continue; }
        if (G.dry) { logf_("[dry-run] would restore %s", t->png); restored++; free(b); continue; }
        if (!make_rw(t->png)) { ui("Cannot remount system partition rw"); failed++; free(b); break; }
        if (write_verified(t->png, b, n) != 0) { failed++; ui("Restore failed: %s", e->chassis); }
        else { restored++; logf_("restored %s", t->png); }
        free(b);
    }
    if (T_n) restore_mount(T[0].png);
    if (restored) {
        ui("%sStock picture restored (%d file%s)", G.dry ? "[dry-run] " : "", restored, restored == 1 ? "" : "s");
        if (!G.dry) ui("Reboot HU: hold volume knob ~30 s");
    } else if (!failed) {
        ui("Already stock (%d files checked)", same);
    }
    if (failed) ui("%d problem(s), see log", failed);
    return failed ? 1 : 0;
}

/* ---- main ------------------------------------------------------------------------------------------------ */
static void write_text(const char *path, const char *text) { write_plain(path, (const unsigned char *)text, (long)strlen(text)); }

static void finish(int rc, const char *cmd) {
    char p[PATHN], buf[MAX_UI * 130];
    long n = 0;
    for (int i = 0; i < G.ui_n; i++) n += snprintf(buf + n, sizeof buf - (size_t)n, "%s\n", G.ui[i]);
    pjoin(p, sizeof p, G.state, "ui.txt");
    write_text(p, buf);
    pjoin(p, sizeof p, G.state, "state.txt");
    write_text(p, rc == 0 ? "ok\n" : "error\n");
    logf_("heroswap %s finished rc=%d", cmd, rc);
    if (G.log_fd >= 0) close(G.log_fd);
    /* copy the log to the stick for install/restore */
    if (G.usb[0] && !G.from_web && strcmp(cmd, "status") != 0 && strcmp(cmd, "preview") != 0) {
        char lp[PATHN], up[PATHN];
        pjoin(lp, sizeof lp, G.state, "last.log");
        snprintf(up, sizeof up, "%s/NBTHero/heroswap.log", G.usb);
        unsigned char *b;
        long ln;
        if (read_all(lp, &b, &ln) == 0) { write_plain(up, b, ln); free(b); }
    }
}

static int usage(void) {
    out(2, "heroswap " HS_VERSION "\nusage: heroswap status|install [--web|--file NAME]|preview --web|--file NAME|restore [--dry-run] [--root DIR] [--state DIR] [--usb DIR] [--inbox DIR]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *cmd = 0;
    G.state = "/var/opt/heroswap";
    G.log_fd = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dry-run")) G.dry = 1;
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) G.root_override = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) G.state = argv[++i];
        else if (!strcmp(argv[i], "--usb") && i + 1 < argc) G.usb_override = argv[++i];
        else if (!strcmp(argv[i], "--inbox") && i + 1 < argc) G.inbox_override = argv[++i];
        else if (!strcmp(argv[i], "--web")) G.want_web = 1;
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) G.pick = argv[++i];
        else if (!cmd) cmd = argv[i];
        else return usage();
    }
    if (!cmd || (strcmp(cmd, "status") && strcmp(cmd, "install") && strcmp(cmd, "preview") && strcmp(cmd, "restore"))) return usage();
    int picks = strcmp(cmd, "install") == 0 || strcmp(cmd, "preview") == 0;
    if ((G.want_web || G.pick) && (!picks || (G.want_web && G.pick))) return usage();
    if (!strcmp(cmd, "preview") && !G.want_web && !G.pick) return usage();
    if (G.pick && (!hero_name(G.pick) || strchr(G.pick, '/'))) return usage();

    mkdirs(G.state);
    char p[PATHN], lock[PATHN];
    pjoin(lock, sizeof lock, G.state, "run.lock");
    int lf = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (lf < 0) {                                        /* stale lock from a crashed run? */
        unsigned char *b;
        long n;
        int alive = 0;
        if (read_all(lock, &b, &n) == 0) {
            b[n] = 0;
            int pid = (int)strtol((char *)b, 0, 10);
            alive = pid > 0 && kill(pid, 0) == 0;
            free(b);
        }
        if (alive) { out(2, "heroswap: another run is active\n"); return 3; }
        unlink(lock);
        lf = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (lf < 0) { out(2, "heroswap: cannot create lock\n"); return 3; }
    }
    char pidtxt[16];
    snprintf(pidtxt, sizeof pidtxt, "%d\n", (int)getpid());
    write(lf, pidtxt, strlen(pidtxt));
    close(lf);

    pjoin(p, sizeof p, G.state, "state.txt");
    write_text(p, "running\n");
    pjoin(p, sizeof p, G.state, strcmp(cmd, "status") && strcmp(cmd, "preview") ? "last.log" : "status.log");
    G.log_fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    logf_("heroswap " HS_VERSION " %s%s", cmd, G.dry ? " (dry-run)" : "");

    int rc;
    if (!find_root()) {
        ui("Hero assets not found on this HU");
        rc = 1;
    } else {
        if (G.root_override) scan_targets();
        find_usb(cmd);
        logf_("root %s, %d hero targets, %s %s", G.root, T_n, G.from_web ? "website" : "usb", G.usb[0] ? G.usb : "-");
        if (!strcmp(cmd, "status")) rc = cmd_status();
        else if (!strcmp(cmd, "install")) rc = cmd_install();
        else if (!strcmp(cmd, "preview")) rc = cmd_preview();
        else rc = cmd_restore();
    }
    finish(rc, cmd);
    unlink(lock);
    return rc;
}
