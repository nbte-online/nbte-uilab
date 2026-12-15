// uilab_app.cpp - libUiLab.so: showcase of the stock HMI components beyond label / button / list, built on the SDK
// declarations added in T1 (docs/sdk-custom-ui.md): gauge (raGaugeModel) as a slider and as an animated bar,
// checkbox (raBoolModel), an int model (raIntModel), focus and shown/hidden notifications of every state, and the
// T9 surfaceComponent experiment (observe only: does the HMI grant RHMI_PERM_LAYER to a local plugin?).
//
// Everything the HMI tells the plugin is logged to /dev/shmem/uilab.log (one line per event, raw Parcel bytes in
// hex), so the unknowns of each component (Parcel layout of a checkbox action, whether type 11 fires) can be read
// off the log instead of guessed.
//
// ids shared with res/UiLab.xml:
//   states   100 main, 110 controls, 120 surface lab
//   actions  21/22 slider press/change, 23 checkbox, 24 push surface ids, 25 reset, 26/27 animated gauge
//   models   40 version, 41 event counter, 42 controls readout, 43 surface status (raDataModel)
//            51 slider (raGaugeModel), 52 animate (raBoolModel), 53 tick (raIntModel), 54 animated bar
//            (raGaugeModel), 61 surface id / 62 layer id (raIntModel, surfaceComponent 122)
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"

#define UILAB_VERSION "0.2.1"

namespace {

const unsigned kStateMain = 100, kStateControls = 110, kStateSurface = 120;
const unsigned kActSliderPress = 21, kActSliderChange = 22, kActCheckbox = 23, kActPushSurface = 24,
               kActReset = 25, kActBarPress = 26, kActBarChange = 27;
const unsigned kModelVersion = 40, kModelEvents = 41, kModelReadout = 42, kModelSurfaceStatus = 43;
const unsigned kModelSlider = 51, kModelAnimate = 52, kModelTick = 53, kModelBar = 54;
const unsigned kModelSurfaceId = 61, kModelLayerId = 62;
// T34 notification experiment (res/UiLab.xml <events>): popup state 700, its text model 44, "Later" action 28,
// popup event 710, status-bar icon event 711. Raised by writing "<mode> <text>" to /dev/shmem/uilab-notify.
const unsigned kModelPopupText = 44, kActPopupLater = 28, kEventPopup = 710, kEventIcon = 711;
const char* const kNotifyFile = "/dev/shmem/uilab-notify";

const char* const kLogPath = "/dev/shmem/uilab.log";
const char* const kSurfaceFile = "/dev/shmem/uilab-surface.txt";
const unsigned kTickMs = 500;
const int kSliderDefault = 50, kBarMax = 100, kBarStep = 5;
const unsigned kLogLimit = 4000;       // lines; the log restarts after that
const unsigned kTickLogEvery = 20;     // animation ticks between two log lines

bmw::PluginApp* g_app;
bmw::PluginApp* g_live;
void* g_vtbl[2 + bmw::kVtblSlots];

int g_slider = kSliderDefault;
bool g_animate = true;
bool g_controlsShown;
bool g_sawShownEvent;   // until the first type-11 event the animation runs unconditionally
int g_bar;
int g_barDir = 1;
unsigned g_tick;
unsigned g_events;
unsigned g_logLines;

// ---- log ----------------------------------------------------------------------------------------------------------

void ulog(const char* fmt, ...) {
    char line[400];
    int h = snprintf(line, sizeof line, "t=%ld ", (long)time(0));
    if (h < 0 || h >= (int)sizeof line) h = 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + h, sizeof line - 1 - (size_t)h, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n += h;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    int flags = O_WRONLY | O_CREAT | O_APPEND;
    if (++g_logLines > kLogLimit) {
        flags |= O_TRUNC;
        g_logLines = 0;
    }
    int fd = open(kLogPath, flags, 0666);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

// "size N: aa bb cc ..." (first 32 bytes) of a Parcel, read through the raw-data accessors only (cursor untouched).
void parcelHex(const bmw::Parcel& p, char* out, size_t cap) {
    const unsigned size = p.size();
    const unsigned char* data = p.getRawData();
    int pos = snprintf(out, cap, "size %u:", size);
    for (unsigned i = 0; data && i < size && i < 32 && pos > 0 && (size_t)pos + 4 < cap; i++)
        pos += snprintf(out + pos, cap - (size_t)pos, " %02x", data[i]);
}

// ---- models -------------------------------------------------------------------------------------------------------

void showReadout(bmw::PluginApp* app) {
    char text[128];
    snprintf(text, sizeof text, "slider %d | animate %s | bar %d | tick %u", g_slider, g_animate ? "on" : "off",
             g_bar, g_tick);
    app->updateModel(kModelReadout, text);
}

void showEvents(bmw::PluginApp* app) {
    char text[96];
    snprintf(text, sizeof text, "HMI events seen: %u (log %s)", g_events, kLogPath);
    app->updateModel(kModelEvents, text);
}

// ---- state notifications: focus (type 1) and shown/hidden (type 11) ----------------------------------------------

struct StateHook {
    unsigned state;
    unsigned type;
    const char* name;
};
const StateHook kHooks[] = {
    {kStateMain, bmw::kHandlerFocus, "focus"},       {kStateMain, bmw::kHandlerShown, "shown"},
    {kStateControls, bmw::kHandlerFocus, "focus"},   {kStateControls, bmw::kHandlerShown, "shown"},
    {kStateSurface, bmw::kHandlerFocus, "focus"},    {kStateSurface, bmw::kHandlerShown, "shown"},
    {700, bmw::kHandlerFocus, "focus"},              {700, bmw::kHandlerShown, "shown"},
};

bool onStateEvent(void* ctx, const bmw::Parcel& args) {
    const StateHook* hook = static_cast<const StateHook*>(ctx);
    char hex[160];
    parcelHex(args, hex, sizeof hex);
    bool value = false;
    const bool ok = args.readBool(value);
    ulog("state %u %s(type %u) = %s [%s]", hook->state, hook->name, hook->type, ok ? (value ? "true" : "false") : "?",
         hex);
    ++g_events;
    if (!g_live) return true;
    if (hook->type == bmw::kHandlerShown) {
        g_sawShownEvent = true;
        if (hook->state == kStateControls) g_controlsShown = ok && value;
    }
    if (hook->state == kStateMain) showEvents(g_live);
    if (hook->state == kStateControls && ok && value) showReadout(g_live);
    return true;
}

// ---- actions ------------------------------------------------------------------------------------------------------

bool onSlider(void* ctx, const bmw::Parcel& args) {
    const unsigned action = *static_cast<const unsigned*>(ctx);
    char hex[160];
    parcelHex(args, hex, sizeof hex);
    int value = 0;
    const bool ok = args.readInt32(value);
    ulog("action %u slider %s = %d%s [%s]", action, action == kActSliderChange ? "change" : "press", value,
         ok ? "" : " (no int32)", hex);
    if (ok) g_slider = value;
    if (g_live) showReadout(g_live);
    return true;
}

bool onBar(void* ctx, const bmw::Parcel& args) {
    const unsigned action = *static_cast<const unsigned*>(ctx);
    char hex[160];
    parcelHex(args, hex, sizeof hex);
    int value = 0;
    const bool ok = args.readInt32(value);
    ulog("action %u bar %s = %d%s [%s]", action, action == kActBarChange ? "change" : "press", value,
         ok ? "" : " (no int32)", hex);
    if (ok) g_bar = value < 0 ? 0 : (value > kBarMax ? kBarMax : value);
    return true;
}

bool onCheckbox(void*, const bmw::Parcel& args) {
    char hex[160];
    parcelHex(args, hex, sizeof hex);
    bool value = false;
    const bool ok = args.readBool(value);
    g_animate = ok ? value : !g_animate;
    ulog("action %u checkbox = %s%s [%s]", kActCheckbox, ok ? (value ? "true" : "false") : "?",
         ok ? "" : " (no bool, toggled)", hex);
    if (!g_live) return true;
    g_live->updateModel(kModelAnimate, g_animate);
    showReadout(g_live);
    return true;
}

bool onReset(void*, const bmw::Parcel&) {
    ulog("action %u reset", kActReset);
    if (!g_live) return true;
    g_slider = kSliderDefault;
    g_bar = 0;
    g_tick = 0;
    g_animate = true;
    g_live->updateModel(kModelSlider, g_slider);
    g_live->updateModel(kModelBar, g_bar);
    g_live->updateModel(kModelTick, 0);
    g_live->updateModel(kModelAnimate, g_animate);
    showReadout(g_live);
    return true;
}

// T9: push a native surface id (and optionally a layer id) into the surfaceComponent's models. The ids come from
// /dev/shmem/uilab-surface.txt ("surface=0x..." / "layer=0x...", written by hand or by a future renderer), never
// invented here. The HMI's answer is in its own log (see docs/sdk-custom-ui.md, "Стан виконання").
bool parseHexField(const char* text, const char* key, unsigned* out) {
    const char* p = strstr(text, key);
    if (!p) return false;
    p += strlen(key);
    char* end = 0;
    long v = strtol(p, &end, 0);
    if (end == p) return false;
    *out = (unsigned)v;
    return true;
}

bool onPushSurface(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    char text[256] = {0};
    int fd = open(kSurfaceFile, O_RDONLY);
    int n = fd >= 0 ? (int)read(fd, text, sizeof text - 1) : -1;
    if (fd >= 0) close(fd);
    unsigned surface = 0, layer = 0;
    if (n <= 0 || !parseHexField(text, "surface=", &surface)) {
        ulog("action %u push surface: no surface= in %s", kActPushSurface, kSurfaceFile);
        g_live->updateModel(kModelSurfaceStatus, "No surface id: write surface=0x... to /dev/shmem/uilab-surface.txt");
        return true;
    }
    const bool haveLayer = parseHexField(text, "layer=", &layer);
    if (haveLayer) {
        ulog("action %u push layer id 0x%x -> model %u", kActPushSurface, layer, kModelLayerId);
        g_live->updateModel(kModelLayerId, (int)layer);
    }
    ulog("action %u push surface id 0x%x -> model %u", kActPushSurface, surface, kModelSurfaceId);
    g_live->updateModel(kModelSurfaceId, (int)surface);
    char status[128];
    snprintf(status, sizeof status, "Pushed surface 0x%x%s - check the HMI log", surface, haveLayer ? " + layer" : "");
    g_live->updateModel(kModelSurfaceStatus, status);
    return true;
}

// ---- T34 notification experiment ---------------------------------------------------------------------------------
// The HMI's popup call format is unknown, so each mode tries one shape; the HMI log says which one opened the popup:
//   map <text>     triggerEventWithMap(710, {0: true})      close          triggerEventWithMap(710, {0: false})
//   plain <text>   triggerEvent(710)                        icon1 / icon0  triggerEventWithMap(711, {0: on})
//   parcel <text>  triggerEvent(710, Parcel(true))
void triggerBool(bmw::PluginApp* app, unsigned event, bool on) {
    bmw::Map<unsigned, bmw::Variant> params;
    params[0].m_obj = new bmw::Variant::ObjectContainer<bool>(on);
    app->triggerEventWithMap(event, params);
}

void pollNotify(bmw::PluginApp* app) {
    char text[200] = {0};
    int fd = open(kNotifyFile, O_RDONLY);
    if (fd < 0) return;
    int n = (int)read(fd, text, sizeof text - 1);
    close(fd);
    fd = open(kNotifyFile, O_WRONLY | O_TRUNC);       // consumed: empty it (unlink is not among the HMI's imports)
    if (fd >= 0) close(fd);
    if (n <= 0) return;
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == ' ')) text[--n] = 0;
    char* message = strchr(text, ' ');
    if (message) *message++ = 0;
    if (message && *message) app->updateModel(kModelPopupText, message);
    ulog("notify %s '%s'", text, message ? message : "");
    if (!strcmp(text, "map")) triggerBool(app, kEventPopup, true);
    else if (!strcmp(text, "close")) triggerBool(app, kEventPopup, false);
    else if (!strcmp(text, "plain")) app->triggerEvent(kEventPopup);
    else if (!strcmp(text, "parcel")) app->triggerEvent(kEventPopup, bmw::Parcel(true));
    else if (!strcmp(text, "icon1")) triggerBool(app, kEventIcon, true);
    else if (!strcmp(text, "icon0")) triggerBool(app, kEventIcon, false);
    else ulog("notify: unknown mode %s", text);
}

bool onPopupLater(void*, const bmw::Parcel&) {
    ulog("action %u popup later", kActPopupLater);
    if (g_live) triggerBool(g_live, kEventPopup, false);
    return true;
}

// ---- animation (bmw::Runnable stand-in: vtable D1, D0, run) -------------------------------------------------------

struct TickRunnable { void** vptr; };
TickRunnable g_runnable;
void* g_runnableVtbl[5];
bool g_ticking;

void runnableNoop(void*) {}

void tickRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app) { g_ticking = false; return; }
    pollNotify(app);
    const bool visible = g_controlsShown || !g_sawShownEvent;
    if (g_animate && visible) {
        g_bar += g_barDir * kBarStep;
        if (g_bar >= kBarMax) { g_bar = kBarMax; g_barDir = -1; }
        if (g_bar <= 0) { g_bar = 0; g_barDir = 1; }
        ++g_tick;
        app->updateModel(kModelBar, g_bar);
        app->updateModel(kModelTick, (int)g_tick);
        showReadout(app);
        if (g_tick % kTickLogEvery == 0) ulog("anim tick %u bar %d", g_tick, g_bar);
    }
    app->post(reinterpret_cast<bmw::Runnable*>(&g_runnable), kTickMs);
}

void startTicking(bmw::PluginApp* app) {
    if (g_ticking) return;
    g_runnableVtbl[2] = reinterpret_cast<void*>(&runnableNoop);
    g_runnableVtbl[3] = reinterpret_cast<void*>(&runnableNoop);
    g_runnableVtbl[4] = reinterpret_cast<void*>(&tickRun);
    g_runnable.vptr = g_runnableVtbl + 2;
    g_ticking = true;
    app->post(reinterpret_cast<bmw::Runnable*>(&g_runnable), kTickMs);
}

// ---- app lifecycle ------------------------------------------------------------------------------------------------

const unsigned kSliderActions[] = {kActSliderPress, kActSliderChange};
const unsigned kBarActions[] = {kActBarPress, kActBarChange};

void addAction(bmw::PluginApp* app, unsigned id, bool (*stub)(void*, const bmw::Parcel&), const void* ctx) {
    bmw::ActionDelegate d;
    d.object = const_cast<void*>(ctx);
    d.stub = stub;
    app->addHandler(id, d);
}

bool appOnInit(bmw::PluginApp* self) {
    g_live = self;
    for (const StateHook& hook : kHooks) {
        bmw::ActionDelegate d;
        d.object = const_cast<StateHook*>(&hook);
        d.stub = &onStateEvent;
        self->addHandler(hook.state, hook.type, d);
    }
    for (const unsigned& id : kSliderActions) addAction(self, id, &onSlider, &id);
    for (const unsigned& id : kBarActions) addAction(self, id, &onBar, &id);
    addAction(self, kActCheckbox, &onCheckbox, 0);
    addAction(self, kActPushSurface, &onPushSurface, 0);
    addAction(self, kActReset, &onReset, 0);
    addAction(self, kActPopupLater, &onPopupLater, 0);
    const bool ok = self->onInit();
    self->updateModel(kModelVersion, "UiLab " UILAB_VERSION " - stock components showcase");
    self->updateModel(kModelSlider, g_slider);
    self->updateModel(kModelAnimate, g_animate);
    self->updateModel(kModelTick, 0);
    self->updateModel(kModelBar, g_bar);
    self->updateModel(kModelSurfaceStatus, "surfaceComponent 122: see the HMI log for RHMI_PERM_LAYER");
    showEvents(self);
    showReadout(self);
    startTicking(self);
    ulog("onInit -> %d", (int)ok);
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    ulog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    ulog("onFinalize");
    g_live = 0;
    self->onFinalize();
}

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    ulog("create(%s) UiLab " UILAB_VERSION, name ? name : "(null)");
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "UiLab"), 1, 0,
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
    ulog("destroy(%p)", app);
    if (!app) return;
    g_live = 0;
    void** vt = *reinterpret_cast<void***>(app);
    reinterpret_cast<void (*)(void*)>(vt[1])(app);
    if (app == g_app) g_app = 0;
}

} // namespace

// Lets the Apps list show the entry page (nbte_apps.hpp).
NBTE_OPEN_SCREEN(g_live, 60)

extern "C" __attribute__((visibility("hidden"))) void _init(void) { ulog("dlopen UiLab " UILAB_VERSION); }

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "UiLab", "bmwssh", 1, &createApp, &destroyApp
};
