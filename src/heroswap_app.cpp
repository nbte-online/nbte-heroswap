// heroswap_app.cpp - libHeroSwap.so: "Hero Image" screen in iDrive (Vehicle Info) for NBT Evo.
//
// The screen only drives the `heroswap` helper that lives next to this library (all file work, backups and
// verification happen there, see heroswap.c). Buttons start the helper in the background; a posted Runnable polls
// <state>/state.txt and shows <state>/ui.txt in the status labels.
//
// Two sources, kept apart on screen:
//   * "Install from website" (button 105) is visible only while `heroswap status` reports a new website picture
//     (<state>/web.txt not empty).
//   * "Install from USB" (button 101) opens hmiState 120: `heroswap status` lists the stick's pictures in
//     <state>/usb.txt, they fill the list (raListModel 49).
// Both lead to the "Now / New" screen (hmiState 130) first: the website button / list row is a combinedAction that
// fires a raAction (31 website, 28 row with { 1 -> row index }) and opens 130. The app runs `heroswap preview`,
// shows <state>/before.png (hero on the HU now) and <state>/after.png (the new one) in raImageModel 52 / 54 and
// enables "Install this picture" (button 176, raAction 26) -> `heroswap install --web | --file NAME`, which writes
// that picture for its own chassis only.
//
// ids shared with HeroSwap.xml:
//   hmiState 100  main: summary line (raDataModel 41), buttons Install from website (105, raAction 24),
//                 Install from USB (101, hmiAction 12 -> state 120), Restore (102, raAction 22),
//                 Status (106, hmiAction 14 -> state 140), Refresh (103, raAction 23),
//                 How to (104, hmiAction 11 -> state 110), version label (raDataModel 46)
//   hmiState 140  status: the other status lines (raDataModel 42..45)
//   hmiState 110  how-to text (static labels)
//   hmiState 120  USB pictures: result labels (raDataModel 48, 50), list (162, raListModel 49, combinedAction 27 =
//                 raAction 28 { 1 -> row index } + hmiAction -> 130)
//   hmiState 130  Now / New: labels 51 / 53, images 52 / 54, result lines 55 / 56, button 176 (raAction 26)
// Component property 3 = visible (bmw::kPropVisible).
// Log: /dev/shmem/heroswap-app.log
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"

#define HS_APP_VERSION "1.3.3"

namespace {

const unsigned kMainState = 100, kUsbState = 120;
const unsigned kActRestore = 22, kActRefresh = 23, kActInstall = 26;
const unsigned kActWeb = 31, kActPick = 28;          // raActions inside combinedActions 30 / 27
const unsigned kActWebOld = 24, kActPickOld = 25;    // same handlers, in case the HMI reports the plain ids
const unsigned kWebButton = 105, kInstallButton = 176;
const unsigned kNowText = 51, kNowImage = 52, kNewText = 53, kNewImage = 54, kPrevLine1 = 55, kPrevLine2 = 56;
const long kMaxPng = 1024 * 1024;
const unsigned kLineModel0 = 41, kLineCount = 5, kVersionModel = 46;
const unsigned kUsbLine1 = 48, kUsbLine2 = 50, kUsbList = 49;
const unsigned kArgRow = 1;                      // list action argument: row index
const char* const kStateDir = "/var/opt/heroswap";
const char* const kLogPath = "/dev/shmem/heroswap-app.log";
const unsigned kPollMs = 700;
const unsigned kMaxPolls = 260;                  // ~3 minutes, then give up waiting
const unsigned kMaxFiles = 16;

enum Job { kJobNone, kJobStatus, kJobPreview, kJobInstall, kJobRestore };
char g_lastNew[128] = "New";   // "New: <file>" of the last preview, kept on screen after Install

bmw::PluginApp* g_app;                           // created object
bmw::PluginApp* g_live;                          // between onInit and onFinalize
void* g_vtbl[2 + bmw::kVtblSlots];
char g_helper[256];
bool g_busy;
unsigned g_polls;
int g_child;                                     // helper pid from spawn(), 0 = unknown (system())
Job g_job;
unsigned g_screen = kMainState;                  // the hmiState that got focus last
char g_files[kMaxFiles][96];                     // rows of the USB list
unsigned g_nfiles;
bool g_previewWeb;                               // what the Now / New screen shows: website picture or g_previewFile
char g_previewFile[96];
bool g_previewOk;                                // preview succeeded and the picture is not installed yet

void alog(const char* fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    int fd = open(kLogPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

int readText(const char* path, char* buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

void statePath(char* dst, size_t n, const char* name) { snprintf(dst, n, "%s/%s", kStateDir, name); }

// copies line `index` (0-based) of text into dst; returns false when there is no such line
bool lineOf(const char* text, unsigned index, char* dst, size_t n) {
    const char* p = text;
    for (unsigned i = 0; i < index && *p; i++) {
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    size_t j = 0;
    while (*p && *p != '\n' && *p != '\r' && j + 1 < n) dst[j++] = *p++;
    dst[j] = 0;
    return j > 0;
}

void showLines(bmw::PluginApp* app, const char* text) {
    for (unsigned i = 0; i < kLineCount; i++) {
        char line[128];
        app->updateModel(kLineModel0 + i, lineOf(text, i, line, sizeof line) ? line : " ");
    }
}

void showUsb(bmw::PluginApp* app, const char* l1, const char* l2) {
    app->updateModel(kUsbLine1, l1 && *l1 ? l1 : " ");
    app->updateModel(kUsbLine2, l2 && *l2 ? l2 : " ");
}

void setVisible(bmw::PluginApp* app, unsigned component, bool visible) {
    bmw::Parcel p(visible);
    app->setProperty(component, bmw::kPropVisible, p);
}

// One-column text list (raListModel): row i = rows[i].
void showList(bmw::PluginApp* app, const char* const* rows, unsigned n) {
    bmw::Map<unsigned, bmw::Variant> cells;
    bmw::DataTableBase table(&cells, 1);
    for (unsigned i = 0; i < n; i++) {
        bmw::Variant& v = cells[i];
        if (v.m_obj) delete v.m_obj;
        v.m_obj = new bmw::Variant::ObjectContainer< bmw::BasicString<char> >(bmw::BasicString<char>(rows[i]));
    }
    app->updateModel(kUsbList, table);
}

void setEnabled(bmw::PluginApp* app, unsigned component, bool enabled) {
    bmw::Parcel p(enabled);
    app->setProperty(component, bmw::kPropEnabled, p);
}

// PNG file -> raImageModel. bmw::Image is constructed in place in a heap block (its size is not in the ABI) and the
// bytes are kept until the next update of the same model, since the Image may only point at them.
void showImage(bmw::PluginApp* app, unsigned model, const char* name) {
    static unsigned char* kept[2];
    int slot = model == kNowImage ? 0 : 1;
    char path[128];
    statePath(path, sizeof path, name);
    unsigned char* data = 0;
    long n = 0;
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        data = static_cast<unsigned char*>(::operator new((size_t)kMaxPng));
        n = (long)read(fd, data, (size_t)kMaxPng);
        close(fd);
        if (n <= 8 || n >= kMaxPng || memcmp(data, "\x89PNG", 4)) { ::operator delete(data); data = 0; n = 0; }
    }
    static const unsigned char kEmpty[1] = {0};
    void* mem = ::operator new(bmw::kImageStorage);
    memset(mem, 0, bmw::kImageStorage);
    bmw::Image* img = new (mem) bmw::Image(data ? data : kEmpty, data ? (unsigned)n : 0u);
    app->updateModel(model, *img);
    if (kept[slot]) ::operator delete(kept[slot]);
    kept[slot] = data;
    alog("image %u <- %s (%ld bytes)", model, name, n);
}

void showPreview(bmw::PluginApp* app, const char* now, const char* fresh, const char* l1, const char* l2) {
    app->updateModel(kNowText, now && *now ? now : "Now");
    app->updateModel(kNewText, fresh && *fresh ? fresh : "New");
    app->updateModel(kPrevLine1, l1 && *l1 ? l1 : " ");
    app->updateModel(kPrevLine2, l2 && *l2 ? l2 : " ");
}

// Website button and USB list from the files `heroswap status` wrote.
void refreshSources(bmw::PluginApp* app) {
    char path[128], buf[kMaxFiles * 100];
    statePath(path, sizeof path, "web.txt");
    bool web = readText(path, buf, sizeof buf) > 0 && buf[0] != '\n';
    setVisible(app, kWebButton, web);

    statePath(path, sizeof path, "usb.txt");
    g_nfiles = 0;
    if (readText(path, buf, sizeof buf) > 0)
        while (g_nfiles < kMaxFiles && lineOf(buf, g_nfiles, g_files[g_nfiles], sizeof g_files[0])) g_nfiles++;
    static char labels[kMaxFiles][120];
    const char* rows[kMaxFiles];
    for (unsigned i = 0; i < g_nfiles; i++) {
        bool all = !strcmp(g_files[i], "hero_ALL.png") || !strcmp(g_files[i], "hero_all.png");
        snprintf(labels[i], sizeof labels[i], "%s%s", g_files[i], all ? "  (every car)" : "");
        rows[i] = labels[i];
    }
    showList(app, rows, g_nfiles);
    alog("sources: website %s, %u USB picture(s)", web ? "new" : "none", g_nfiles);
}

bool findHelper() {
    static const char* const dirs[] = {"/var/opt/hmi/data/ID5/Plugins/HeroSwap", "/opt/hmi/ID5/data/rw/Plugins/HeroSwap",
                                       "/opt/hmi/ID5/data/ro/Plugins/HeroSwap", "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/HeroSwap", 0};
    for (int i = 0; dirs[i]; i++) {
        snprintf(g_helper, sizeof g_helper, "%s/heroswap-qnx", dirs[i]);
        if (access(g_helper, F_OK) == 0) return true;
    }
    g_helper[0] = 0;
    return false;
}

// ---- helper finished --------------------------------------------------------------------------------------------
void helperDone(bmw::PluginApp* app, const char* ui, bool ok) {
    Job job = g_job;
    g_job = kJobNone;
    char l1[128] = "", l2[128] = "";
    lineOf(ui, 0, l1, sizeof l1);
    lineOf(ui, 1, l2, sizeof l2);
    switch (job) {
    case kJobStatus:
        showLines(app, ui);
        refreshSources(app);
        {   // always: the USB screen labels also show in the right-hand preview of the main screen
            if (g_nfiles) {
                char t[64];
                snprintf(t, sizeof t, "Pick a picture (%u on USB)", g_nfiles);
                showUsb(app, t, "It is written for its chassis only");
            } else {
                char p[128], buf[1024], line[128] = "";
                statePath(p, sizeof p, "ui.txt");
                if (readText(p, buf, sizeof buf) > 0)   // last status line: "No USB stick..." / "USB: no hero_..."
                    for (unsigned i = 0; lineOf(buf, i, p, sizeof p); i++) snprintf(line, sizeof line, "%s", p);
                showUsb(app, line[0] ? line : "No pictures on USB", "NBTHero/hero_<CHASSIS>.png");
            }
        }
        break;
    case kJobPreview: {
        char now[128] = "Now", fresh[128] = "New", r1[128] = "", r2[128] = "", line[128];
        for (unsigned i = 0; lineOf(ui, i, line, sizeof line); i++) {
            if (!strncmp(line, "Now: ", 5)) snprintf(now, sizeof now, "%s", line);
            else if (!strncmp(line, "New: ", 5)) snprintf(fresh, sizeof fresh, "%s", line);
            else if (!r1[0]) snprintf(r1, sizeof r1, "%s", line);
            else if (!r2[0]) snprintf(r2, sizeof r2, "%s", line);
        }
        snprintf(g_lastNew, sizeof g_lastNew, "%s", fresh);
        g_previewOk = ok && !strstr(ui, "Already installed");
        showImage(app, kNowImage, "before.png");
        showImage(app, kNewImage, "after.png");
        showPreview(app, now, fresh, r1, g_previewOk ? "Press Install this picture" : r2);
        setEnabled(app, kInstallButton, g_previewOk);
        break;
    }
    case kJobInstall:
        // keep the "New: <file>" line; the result goes to the two lines below, short enough to clear the pictures
        showPreview(app, ok ? "Now: installed" : "Now: unchanged", g_lastNew, l1,
                    ok ? "Reboot: hold volume knob 30 s" : l2);
        showLines(app, ui);
        if (ok) {
            g_previewOk = false;
            setEnabled(app, kInstallButton, false);
            showImage(app, kNowImage, "after.png");      // what the HU has now
            if (g_previewWeb) setVisible(app, kWebButton, false);   // applied: the button goes until the next upload
        }
        break;
    default:
        showLines(app, ui);
        break;
    }
}

// ---- polling (bmw::Runnable stand-in: vtable D1, D0, run) ------------------------------------------------------
struct PollRunnable { void** vptr; };
PollRunnable g_poll;
void* g_pollVtbl[5];
void runnableNoop(void*) {}

void pollRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app || !g_busy) return;
    char path[128], st[32], ui[1024];
    statePath(path, sizeof path, "state.txt");
    int n = readText(path, st, sizeof st);
    bool running = n < 0 || (n >= 7 && !strncmp(st, "running", 7));   // missing = helper not started yet
    if (g_polls == 0) alog("poll: first run, state %s", n < 0 ? "(none)" : st);
    bool gone = false;
    if (g_child > 0) {
        int status = 0;
        int r = waitpid(g_child, &status, QM_WNOHANG);   // reap; -1 (ECHILD) when HmiMain3D reaps children itself
        if (r == g_child) { gone = true; g_child = 0; }
    }
    if (gone && n < 0) {                                  // exited without writing state.txt: did not start
        g_busy = false;
        g_job = kJobNone;
        showLines(app, "Helper could not start\nSee /dev/shmem/heroswap-app.log");
        alog("helper exited without state.txt");
        return;
    }
    if (running && ++g_polls < kMaxPolls) {
        app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
        return;
    }
    g_busy = false;
    statePath(path, sizeof path, "ui.txt");
    if (running) { g_job = kJobNone; showLines(app, "Helper did not finish in time\nSee /var/opt/heroswap/last.log"); }
    else if (readText(path, ui, sizeof ui) >= 0) helperDone(app, ui, n >= 2 && !strncmp(st, "ok", 2));
    else { g_job = kJobNone; showLines(app, "No result from helper"); }
    alog("helper finished: %s", running ? "timeout" : st);
}

void startPolling(bmw::PluginApp* app) {
    if (!g_pollVtbl[4]) {
        void** base = reinterpret_cast<void**>(dlsym(QM_RTLD_DEFAULT, "_ZTVN3bmw8RunnableE"));
        if (base) memcpy(g_pollVtbl, base, sizeof g_pollVtbl);
        g_pollVtbl[2] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[3] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[4] = reinterpret_cast<void*>(&pollRun);
        g_poll.vptr = g_pollVtbl + 2;
        alog("Runnable vtable %s", base ? "from libCoreFramework" : "built locally");
    }
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
}

// Start the helper directly (no shell): stdio on /dev/null, own process group, default signal dispositions and an
// empty mask (HmiMain3D blocks / redirects signals; a child inheriting that misbehaves). Returns pid or -1.
int spawnHelper(const char* cmd, const char* opt, const char* val) {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) { alog("open /dev/null failed, errno %d", qm_errno); return -1; }
    int fdmap[3] = {nullfd, nullfd, nullfd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    char arg0[] = "heroswap-qnx";
    char arg1[16], arg2[16], arg3[100];
    snprintf(arg1, sizeof arg1, "%s", cmd);
    snprintf(arg2, sizeof arg2, "%s", opt ? opt : "");
    snprintf(arg3, sizeof arg3, "%s", val ? val : "");
    char* argv[] = {arg0, arg1, opt ? arg2 : 0, val ? arg3 : 0, 0};
    char env0[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    char env1[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib";
    char* envp[] = {env0, env1, 0};
    int pid = spawn(g_helper, 3, fdmap, &inh, argv, envp);
    int err = qm_errno;
    close(nullfd);
    alog("spawn(%s %s %s %s) -> %d%s", g_helper, cmd, opt ? opt : "", val ? val : "", pid, pid <= 0 ? " (failed)" : "");
    if (pid <= 0) alog("spawn errno %d", err);
    return pid;
}

// opt / val: extra arguments ("--web", or "--file" + a name from usb.txt: hero_*.png, checked by the helper too)
bool runHelper(bmw::PluginApp* app, Job job, const char* cmd, const char* opt, const char* val, const char* waitText) {
    if (g_busy) { alog("busy, %s ignored", cmd); return false; }
    if (!g_helper[0] && !findHelper()) { showLines(app, "heroswap helper missing\nReinstall the HeroSwap plugin"); return false; }
    char path[128];
    mkdir(kStateDir, 0775);
    statePath(path, sizeof path, "state.txt");
    unlink(path);
    if (waitText) showLines(app, waitText);
    g_job = job;
    g_child = spawnHelper(cmd, opt, val);
    if (g_child <= 0) {
        g_child = 0;
        char line[600];
        snprintf(line, sizeof line, "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin %s %s %s '%s' >/dev/null 2>&1 &", g_helper,
                 cmd, opt ? opt : "", val ? val : "");
        int rc = system(line);
        alog("fallback system(%s) -> %d", line, rc);
    }
    g_busy = true;
    g_polls = 0;
    startPolling(app);
    return true;
}

// ---- handlers -----------------------------------------------------------------------------------------------
// Opens the Now / New screen for a picture (HMI switches to state 130 by itself, combinedAction).
void startPreview(bmw::PluginApp* app, bool web, const char* file) {
    g_previewWeb = web;
    snprintf(g_previewFile, sizeof g_previewFile, "%s", web ? "" : file);
    g_previewOk = false;
    setEnabled(app, kInstallButton, false);
    showPreview(app, "Now", web ? "New: website picture" : "New", "Loading...", 0);
    if (g_busy) { showPreview(app, 0, 0, "Busy, go back and try again", 0); return; }
    if (web) runHelper(app, kJobPreview, "preview", "--web", 0, 0);
    else runHelper(app, kJobPreview, "preview", "--file", g_previewFile, 0);
}

bool onWeb(void*, const bmw::Parcel&) {
    if (g_live) startPreview(g_live, true, 0);
    return true;
}
bool onInstall(void*, const bmw::Parcel&) {
    bmw::PluginApp* app = g_live;
    if (!app) return true;
    if (!g_previewOk) { alog("install pressed without a valid preview"); return true; }
    if (g_busy) { showPreview(app, 0, 0, "Busy, try again in a moment", 0); return true; }
    setEnabled(app, kInstallButton, false);
    showPreview(app, 0, 0, "Installing...", "Do not switch the car off");
    if (g_previewWeb) runHelper(app, kJobInstall, "install", "--web", 0, 0);
    else runHelper(app, kJobInstall, "install", "--file", g_previewFile, 0);
    return true;
}
bool onRestore(void*, const bmw::Parcel&) {
    if (g_live) runHelper(g_live, kJobRestore, "restore", 0, 0, "Restoring stock picture...\nDo not switch the car off");
    return true;
}
bool onRefresh(void*, const bmw::Parcel&) {
    if (g_live) runHelper(g_live, kJobStatus, "status", 0, 0, "Checking...");
    return true;
}
bool onMainFocus(void*, const bmw::Parcel&) {
    g_screen = kMainState;
    if (g_live && !g_busy) runHelper(g_live, kJobStatus, "status", 0, 0, "Checking...");
    return true;
}
bool onUsbFocus(void*, const bmw::Parcel&) {
    g_screen = kUsbState;
    if (!g_live || g_busy) return true;
    showUsb(g_live, "Reading USB stick...", 0);
    runHelper(g_live, kJobStatus, "status", 0, 0, 0);
    return true;
}

// Row index of a list action: argument 1, an int Variant (type 0x10); other integer-like types are logged.
bool rowOf(const bmw::Map<unsigned, bmw::Variant>& args, int* row) {
    const bmw::Variant* v = args.find(kArgRow);
    if (!v || !v->m_obj) { alog("pick: no argument 1 (%u args)", 0u); return false; }
    int type = v->m_obj->type();
    int value = *reinterpret_cast<const int*>(reinterpret_cast<const char*>(v->m_obj) + 4);
    alog("pick: arg 1 type 0x%x value %d", type, value);
    if (type != bmw::Variant::kTypeInt && (value < 0 || value >= (int)kMaxFiles)) return false;
    *row = value;
    return true;
}

bool onPick(void*, const bmw::Map<unsigned, bmw::Variant>& args) {
    bmw::PluginApp* app = g_live;
    int row = -1;
    if (!app || !rowOf(args, &row)) return true;
    if (row < 0 || (unsigned)row >= g_nfiles) { alog("pick: row %d of %u", row, g_nfiles); return true; }
    startPreview(app, false, g_files[row]);
    return true;
}

void addAction(bmw::PluginApp* self, unsigned id, bool (*stub)(void*, const bmw::Parcel&)) {
    bmw::ActionDelegate d;
    d.object = self;
    d.stub = stub;
    self->addHandler(id, d);
}

void addFocus(bmw::PluginApp* self, unsigned state, bool (*stub)(void*, const bmw::Parcel&)) {
    bmw::ActionDelegate d;
    d.object = self;
    d.stub = stub;
    self->addHandler(state, bmw::kHandlerFocus, d);
}

bool appOnInit(bmw::PluginApp* self) {
    g_live = self;
    addAction(self, kActWeb, &onWeb);
    addAction(self, kActWebOld, &onWeb);
    addAction(self, kActInstall, &onInstall);
    addAction(self, kActRestore, &onRestore);
    addAction(self, kActRefresh, &onRefresh);
    bmw::MapDelegate pick;
    pick.object = self;
    pick.stub = &onPick;
    self->addHandlerWithMap(kActPick, pick);
    self->addHandlerWithMap(kActPickOld, pick);
    addFocus(self, kMainState, &onMainFocus);
    addFocus(self, kUsbState, &onUsbFocus);
    bool ok = self->onInit();
    findHelper();
    self->updateModel(kVersionModel, "HeroSwap " HS_APP_VERSION);
    showLines(self, g_helper[0] ? "Open to check the status" : "heroswap helper missing");
    setVisible(self, kWebButton, false);
    setEnabled(self, kInstallButton, false);
    alog("onInit -> %d, helper %s", (int)ok, g_helper[0] ? g_helper : "(missing)");
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    alog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    alog("onFinalize");
    g_live = 0;
    g_busy = false;
    g_job = kJobNone;
    self->onFinalize();
}

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    alog("create(%s) HeroSwap " HS_APP_VERSION, name ? name : "(null)");
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "HeroSwap"), 1, 0,
                                                   bmw::RHMI_INTERFACE_VERSION_1, params, config);
    void** base = *reinterpret_cast<void***>(app);
    memcpy(g_vtbl, base - 2, sizeof g_vtbl);
    g_vtbl[2 + bmw::kSlotOnInit] = reinterpret_cast<void*>(&appOnInit);
    g_vtbl[2 + bmw::kSlotOnError] = reinterpret_cast<void*>(&appOnError);
    g_vtbl[2 + bmw::kSlotOnFinalize] = reinterpret_cast<void*>(&appOnFinalize);
    *reinterpret_cast<void***>(app) = g_vtbl + 2;
    g_app = app;
    return app;
}

void destroyApp(void* app) {
    alog("destroy(%p)", app);
    if (!app) return;
    g_live = 0;
    void** vt = *reinterpret_cast<void***>(app);
    reinterpret_cast<void (*)(void*)>(vt[1])(app);   // deleting destructor
    if (app == g_app) g_app = 0;
}

} // namespace

// Lets the Apps list show this screen (nbte_apps.hpp).
NBTE_OPEN_SCREEN(g_live, 60)

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "Hero Image", "bmwssh", 1, &createApp, &destroyApp
};
