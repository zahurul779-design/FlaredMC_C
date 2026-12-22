#include <pl/Input.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#include <android/log.h>
#include <android/looper.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PojavControls", __VA_ARGS__)

namespace {
using json = nlohmann::json;
namespace mm = pl::modmenu;

// ---------- main-thread queue ----------
std::mutex qMutex;
std::deque<std::function<void()>> queue;
int wakeFd = -1;

int drain(int fd, int, void *) {
    eventfd_t v;
    eventfd_read(fd, &v);
    for (;;) {
        std::function<void()> f;
        {
            std::lock_guard l(qMutex);
            if (queue.empty()) return 1;
            f = std::move(queue.front());
            queue.pop_front();
        }
        f();
    }
}

void post(std::function<void()> f) {
    {
        std::lock_guard l(qMutex);
        if (wakeFd < 0 && gettid() == getpid()) {
            if (ALooper *looper = ALooper_forThread()) {
                wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                ALooper_addFd(looper, wakeFd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, drain, nullptr);
            }
        }
        if (wakeFd >= 0) {
            queue.push_back(std::move(f));
            eventfd_write(wakeFd, 1);
            return;
        }
    }
    f();
}

// ---------- Android input injection ----------
JavaVM *vm = nullptr;
bool injecting = false;

JNIEnv *env() {
    if (!vm) {
        using Fn = jint (*)(JavaVM **, jsize, jsize *);
        void *lib = dlopen("libnativehelper.so", RTLD_NOW);
        auto get = lib ? reinterpret_cast<Fn>(dlsym(lib, "JNI_GetCreatedJavaVMs")) : nullptr;
        jsize n = 0;
        if (get) get(&vm, 1, &n);
    }
    if (!vm) return nullptr;
    JNIEnv *e = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&e), JNI_VERSION_1_6) != JNI_OK)
        vm->AttachCurrentThread(&e, nullptr);
    return e;
}

jobject field(JNIEnv *e, jobject o, const char *name, const char *sig) {
    jfieldID id = e->GetFieldID(e->GetObjectClass(o), name, sig);
    return id ? e->GetObjectField(o, id) : nullptr;
}

// Returns the focused Activity. Caller owns a JNI local frame.
jobject activity(JNIEnv *e) {
    jclass at = e->FindClass("android/app/ActivityThread");
    jmethodID cur = e->GetStaticMethodID(at, "currentActivityThread", "()Landroid/app/ActivityThread;");
    jobject thread = e->CallStaticObjectMethod(at, cur);
    jobject map = field(e, thread, "mActivities", "Landroid/util/ArrayMap;");
    if (!map) return nullptr;
    jclass mc = e->GetObjectClass(map);
    int n = e->CallIntMethod(map, e->GetMethodID(mc, "size", "()I"));
    jmethodID valueAt = e->GetMethodID(mc, "valueAt", "(I)Ljava/lang/Object;");
    for (int i = 0; i < n; ++i) {
        jobject rec = e->CallObjectMethod(map, valueAt, i);
        jobject act = field(e, rec, "activity", "Landroid/app/Activity;");
        if (act && e->CallBooleanMethod(act, e->GetMethodID(e->GetObjectClass(act), "hasWindowFocus", "()Z")))
            return act;
    }
    return nullptr;
}

jlong uptime() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

void dispatch(JNIEnv *e, jobject act, const char *method, const char *sig, jobject event) {
    injecting = true;
    e->CallBooleanMethod(act, e->GetMethodID(e->GetObjectClass(act), method, sig), event);
    injecting = false;
}

int metaState = 0, mouseState = 0;
jlong mouseDownTime = 0;

void sendKey(int code, bool down) {
    JNIEnv *e = env();
    if (!e || e->PushLocalFrame(64) != 0) return;
    int bit = code == 59 ? 0x41 : code == 113 ? 0x3000 : 0; // shift / ctrl meta
    metaState = down ? metaState | bit : metaState & ~bit;
    if (jobject act = activity(e)) {
        jclass kc = e->FindClass("android/view/KeyEvent");
        jlong now = uptime();
        jobject ev = e->NewObject(kc, e->GetMethodID(kc, "<init>", "(JJIIIIIIII)V"), now, now,
                                  down ? 0 : 1, code, 0, metaState, -1, 0, 0, 0x101);
        dispatch(e, act, "dispatchKeyEvent", "(Landroid/view/KeyEvent;)Z", ev);
    }
    if (e->ExceptionCheck()) { e->ExceptionDescribe(); e->ExceptionClear(); }
    e->PopLocalFrame(nullptr);
}

void motion(JNIEnv *e, jobject act, int action, bool generic) {
    jclass pc = e->FindClass("android/view/MotionEvent$PointerProperties");
    jclass cc = e->FindClass("android/view/MotionEvent$PointerCoords");
    jobject prop = e->NewObject(pc, e->GetMethodID(pc, "<init>", "()V"));
    jobject coord = e->NewObject(cc, e->GetMethodID(cc, "<init>", "()V"));
    e->SetIntField(prop, e->GetFieldID(pc, "toolType", "I"), 3); // mouse

    jobject win = e->CallObjectMethod(act, e->GetMethodID(e->GetObjectClass(act), "getWindow", "()Landroid/view/Window;"));
    jobject view = e->CallObjectMethod(win, e->GetMethodID(e->GetObjectClass(win), "getDecorView", "()Landroid/view/View;"));
    jclass vc = e->GetObjectClass(view);
    e->SetFloatField(coord, e->GetFieldID(cc, "x", "F"), e->CallIntMethod(view, e->GetMethodID(vc, "getWidth", "()I")) / 2.f);
    e->SetFloatField(coord, e->GetFieldID(cc, "y", "F"), e->CallIntMethod(view, e->GetMethodID(vc, "getHeight", "()I")) / 2.f);

    jclass mc = e->FindClass("android/view/MotionEvent");
    jmethodID obtain = e->GetStaticMethodID(mc, "obtain",
        "(JJII[Landroid/view/MotionEvent$PointerProperties;[Landroid/view/MotionEvent$PointerCoords;IIFFIIII)Landroid/view/MotionEvent;");
    jobject ev = e->CallStaticObjectMethod(mc, obtain, mouseDownTime, uptime(), action, 1,
        e->NewObjectArray(1, pc, prop), e->NewObjectArray(1, cc, coord),
        metaState, mouseState, 1.f, 1.f, 0, 0, 0x2002, 0);
    dispatch(e, act, generic ? "dispatchGenericMotionEvent" : "dispatchTouchEvent", "(Landroid/view/MotionEvent;)Z", ev);
}

void sendMouse(int button, bool down) {
    JNIEnv *e = env();
    if (!e || e->PushLocalFrame(64) != 0) return;
    int before = mouseState;
    mouseState = down ? before | button : before & ~button;
    if (jobject act = activity(e)) {
        if (down) {
            if (!before) { mouseDownTime = uptime(); motion(e, act, 0, false); }
            motion(e, act, 11, true); // BUTTON_PRESS
        } else {
            motion(e, act, 12, true); // BUTTON_RELEASE
            if (!mouseState) motion(e, act, 1, false);
        }
    }
    if (e->ExceptionCheck()) { e->ExceptionDescribe(); e->ExceptionClear(); }
    e->PopLocalFrame(nullptr);
}

// ---------- model ----------
struct Button {
    int id = 0;
    std::string name = "Button";
    std::array<std::string, 4> slot{"none", "none", "none", "none"};
    float x = 200, y = 200, w = 140, h = 140, opacity = 0.6f;
    int pointer = -1; // runtime only
};

std::recursive_mutex mtx;
std::vector<Button> buttons;
std::map<int, int> held; // input code -> number of buttons holding it
std::filesystem::path file;
std::string modId;
bool visible = true, editing = false, resizing = false, enabled = false;
float scale = 1.f, grabX = 0, grabY = 0;
int nextId = 1;

// Mouse buttons are negative, keys are Android keycodes, 0 is nothing.
int codeOf(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    static const std::map<std::string, int> names{
        {"lmb", -1}, {"rmb", -2}, {"mmb", -4}, {"space", 62}, {"shift", 59}, {"ctrl", 113},
        {"esc", 111}, {"tab", 61}, {"enter", 66}};
    if (auto it = names.find(s); it != names.end()) return it->second;
    if (s.size() == 1 && s[0] >= '0' && s[0] <= '9') return 7 + s[0] - '0';
    if (s.size() == 1 && s[0] >= 'a' && s[0] <= 'z') return 29 + s[0] - 'a';
    for (int i = 1; i <= 12; ++i)
        if (s == "f" + std::to_string(i)) return 130 + i;
    return 0;
}

void emit(int code, bool down) {
    post([=] { code < 0 ? sendMouse(-code, down) : sendKey(code, down); });
}

void press(Button &b) {
    for (auto &s : b.slot)
        if (int c = codeOf(s); c && held[c]++ == 0) emit(c, true);
}

void release(Button &b) {
    if (b.pointer < 0) return;
    b.pointer = -1;
    if (editing) return;
    for (auto &s : b.slot)
        if (int c = codeOf(s); c && held[c] > 0 && --held[c] == 0) emit(c, false);
}

void releaseAll() { for (auto &b : buttons) release(b); }

void save() {
    json j{{"scale", scale}, {"visible", visible}, {"buttons", json::array()}};
    for (auto &b : buttons)
        j["buttons"].push_back({{"id", b.id}, {"name", b.name}, {"slots", b.slot}, {"x", b.x},
                                {"y", b.y}, {"w", b.w}, {"h", b.h}, {"opacity", b.opacity}});
    auto tmp = file;
    tmp += ".tmp";
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream out(tmp);
    out << j.dump(2);
    out.close();
    if (out) std::filesystem::rename(tmp, file, ec);
}

void loadLayout() {
    std::ifstream in(file);
    if (!in) {
        buttons = {{nextId++, "USE JUMP", {"rmb", "space", "none", "none"}}};
        return;
    }
    try {
        json j = json::parse(in);
        scale = j.value("scale", 1.f);
        visible = j.value("visible", true);
        for (auto &v : j.at("buttons")) {
            Button b;
            b.id = v.at("id");
            b.name = v.value("name", b.name);
            b.slot = v.value("slots", b.slot);
            b.x = v.value("x", b.x);
            b.y = v.value("y", b.y);
            b.w = v.value("w", b.w);
            b.h = v.value("h", b.h);
            b.opacity = v.value("opacity", b.opacity);
            nextId = std::max(nextId, b.id + 1);
            buttons.push_back(b);
        }
    } catch (const std::exception &ex) {
        LOGE("bad layout.json: %s", ex.what());
        std::error_code ec;
        std::filesystem::copy_file(file, file.string() + ".bak",
                                   std::filesystem::copy_options::overwrite_existing, ec);
    }
}

// ---------- drawing: each button is a generated RGBA image ----------
// 5x7 font, one column per byte: A-Z then 0-9
const unsigned char font[36][5] = {
{126,17,17,17,126},{127,73,73,73,54},{62,65,65,65,34},{127,65,65,34,28},{127,73,73,73,65},{127,9,9,9,1},
{62,65,73,73,122},{127,8,8,8,127},{0,65,127,65,0},{32,64,65,63,1},{127,8,20,34,65},{127,64,64,64,64},
{127,2,12,2,127},{127,4,8,16,127},{62,65,65,65,62},{127,9,9,9,6},{62,65,81,33,94},{127,9,25,41,70},
{70,73,73,73,49},{1,1,127,1,1},{63,64,64,64,63},{31,32,64,32,31},{63,64,56,64,63},{99,20,8,20,99},
{7,8,112,8,7},{97,81,73,69,67},
{62,81,73,69,62},{0,66,127,64,0},{66,97,81,73,70},{33,65,69,75,49},{24,20,18,127,16},
{39,69,69,69,57},{60,74,73,73,48},{1,113,9,5,3},{54,73,73,73,54},{6,73,73,41,30}};

std::map<int, std::string> drawnKey;

void redraw() {
    std::lock_guard l(mtx);
    std::vector<mm::DrawCommand> cmds;
    for (auto &b : buttons) {
        if (!visible || !enabled) break;
        std::string image = "pojav.img." + std::to_string(b.id);
        std::string key = b.name + std::to_string(int(b.w)) + "x" + std::to_string(int(b.h)) +
                          ":" + std::to_string(b.opacity) + (editing ? "e" : "");
        if (drawnKey[b.id] != key) {
            const int W = std::max(8, int(b.w / 2)), H = std::max(8, int(b.h / 2));
            std::vector<unsigned char> px(W * H * 4);
            auto put = [&](int x, int y, int r, int g, int bl, float a) {
                if (x < 0 || y < 0 || x >= W || y >= H) return;
                unsigned char *p = &px[(y * W + x) * 4];
                p[0] = r; p[1] = g; p[2] = bl; p[3] = static_cast<unsigned char>(a * 255);
            };
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    bool edge = x < 2 || y < 2 || x >= W - 2 || y >= H - 2;
                    bool handle = editing && x >= W * 3 / 4 && y >= H * 3 / 4;
                    int c = edge ? 230 : 30;
                    put(x, y, handle ? 255 : c, handle ? 180 : c, handle ? 0 : c, b.opacity);
                }
            int len = std::max<int>(1, b.name.size());
            int s = std::max(1, std::min((W - 6) / (len * 6), H / 14));
            int ox = (W - len * 6 * s) / 2, oy = (H - 7 * s) / 2;
            for (size_t i = 0; i < b.name.size(); ++i) {
                unsigned char ch = std::toupper(static_cast<unsigned char>(b.name[i]));
                int g = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= '0' && ch <= '9' ? 26 + ch - '0' : -1;
                if (g < 0) continue;
                for (int col = 0; col < 5; ++col)
                    for (int row = 0; row < 7; ++row)
                        if (font[g][col] >> row & 1)
                            for (int k = 0; k < s * s; ++k)
                                put(ox + (int(i) * 6 + col) * s + k % s, oy + row * s + k / s,
                                    255, 255, 255, std::min(1.f, b.opacity + 0.3f));
            }
            if (mm::registerImage(image, px, W, H)) drawnKey[b.id] = key;
        }
        mm::DrawCommand c{};
        c.type = mm::DrawCommandType::Image;
        c.x = b.x * scale;
        c.y = b.y * scale;
        c.w = b.w * scale;
        c.h = b.h * scale;
        c.imageId = image;
        cmds.push_back(c);
    }
    mm::submitDrawCommands("pojav.main", cmds);
}

// ---------- touch ----------
bool onTouch(const pl::input::TouchEvent &ev) {
    if (injecting || !enabled) return false;
    post([] {}); // captures the main looper on first touch
    std::lock_guard l(mtx);
    const int action = ev.action & 0xff;
    for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
        Button &b = *it;
        if (action == 0 || action == 5) { // DOWN, POINTER_DOWN
            if (!visible || b.pointer >= 0 || ev.x < b.x || ev.x > b.x + b.w ||
                ev.y < b.y || ev.y > b.y + b.h) continue;
            b.pointer = ev.pointerId;
            if (editing) {
                resizing = ev.x > b.x + b.w * .75f && ev.y > b.y + b.h * .75f;
                grabX = ev.x - (resizing ? b.w : b.x);
                grabY = ev.y - (resizing ? b.h : b.y);
            } else press(b);
            return true;
        }
        if (action == 3 && b.pointer >= 0) { releaseAll(); return true; } // CANCEL
        if (b.pointer != ev.pointerId) continue;
        if (action == 2 && editing) {
            if (resizing) {
                b.w = std::clamp(ev.x - grabX, 40.f, 600.f);
                b.h = std::clamp(ev.y - grabY, 40.f, 600.f);
            } else {
                b.x = ev.x - grabX;
                b.y = ev.y - grabY;
            }
            post(redraw);
        } else if (action == 1 || action == 6) {
            release(b);
            if (editing) save();
        }
        return true;
    }
    return false;
}

// ---------- menu ----------
void addButtonModule(const Button &b);

void onButtonConfig(std::string_view module, std::string_view k, std::string_view v) {
    std::string mid(module), key(k), value(v);
    post([=] {
        std::lock_guard l(mtx);
        int id = std::stoi(mid.substr(mid.rfind('.') + 1));
        auto it = std::find_if(buttons.begin(), buttons.end(), [&](auto &b) { return b.id == id; });
        if (it == buttons.end()) return;
        release(*it);
        try {
            if (key == "name") it->name = value.substr(0, 16);
            else if (key == "w") it->w = std::stof(value);
            else if (key == "h") it->h = std::stof(value);
            else if (key == "opacity") it->opacity = std::stof(value) / 100.f;
            else if (key == "delete" && value == "true") {
                buttons.erase(it);
                mm::unregisterModule(mid);
            } else if (key.starts_with("slot")) it->slot.at(key.back() - '1') = value;
        } catch (const std::exception &ex) { LOGE("config: %s", ex.what()); }
        save();
        redraw();
    });
}

void addButtonModule(const Button &b) {
    std::string mid = "pojav.btn." + std::to_string(b.id);
    mm::ModuleBuilder m(mid, "Button " + std::to_string(b.id) + ": " + b.name);
    m.modId(modId)
        .description("Slots: none, lmb, rmb, mmb, space, shift, ctrl, a-z, 0-9, f1-f12, esc, tab, enter")
        .defaultEnabled(true)
        .onConfigChanged(onButtonConfig)
        .config("name", "Name", mm::ConfigType::Text, b.name, "", "");
    for (int i = 0; i < 4; ++i)
        m.config("slot" + std::to_string(i + 1), "Slot " + std::to_string(i + 1),
                 mm::ConfigType::Text, b.slot[i], "", "");
    m.config("w", "Width", mm::ConfigType::SliderInt, std::to_string(int(b.w)), "40", "600")
        .config("h", "Height", mm::ConfigType::SliderInt, std::to_string(int(b.h)), "40", "600")
        .config("opacity", "Opacity %", mm::ConfigType::SliderInt, std::to_string(int(b.opacity * 100)), "10", "100")
        .config("delete", "Delete this button", mm::ConfigType::Toggle, "false", "", "")
        .registerModule();
}

void onMainConfig(std::string_view, std::string_view k, std::string_view v) {
    std::string key(k), value(v);
    post([=] {
        std::lock_guard l(mtx);
        releaseAll();
        if (key == "visible") visible = value == "true";
        else if (key == "edit") editing = value == "true";
        else if (key == "scale") {
            try { scale = std::stof(value); } catch (const std::exception &) {}
        } else if (key == "add") { // any flip of the switch adds one
            Button b;
            b.id = nextId++;
            buttons.push_back(b);
            addButtonModule(b);
        }
        save();
        redraw();
    });
}

void onMainToggle(std::string_view, bool on) {
    post([=] {
        std::lock_guard l(mtx);
        if (!on) releaseAll();
        visible = on;
        save();
        redraw();
    });
}

class PojavMod {
public:
    static PojavMod &instance() { static PojavMod m; return m; }
    PojavMod() : mSelf(*ll::mod::NativeMod::current()) {}
    ll::mod::NativeMod &getSelf() const { return mSelf; }

    bool load() {
        modId = std::string(mSelf.getId());
        file = std::filesystem::path(mSelf.getConfigDir()) / "layout.json";
        loadLayout();
        return true;
    }
    bool enable() {
        std::lock_guard l(mtx);
        mm::ModuleBuilder("pojav.main", "Pojav Controls")
            .modId(modId)
            .description("Custom multi-keybind buttons")
            .defaultEnabled(visible)
            .onToggle(onMainToggle)
            .onConfigChanged(onMainConfig)
            .config("visible", "Show overlay", mm::ConfigType::Toggle, visible ? "true" : "false", "", "")
            .config("edit", "Edit layout mode", mm::ConfigType::Toggle, "false", "", "")
            .config("add", "Add new button (flip)", mm::ConfigType::Toggle, "false", "", "")
            .config("scale", "Draw scale", mm::ConfigType::SliderFloat, std::to_string(scale), "0.25", "4.0")
            .registerModule();
        for (auto &b : buttons) addButtonModule(b);
        static bool registered = false; // the SDK has no unregister for input
        if (!registered) pl::input::registerTouchCallback(onTouch);
        registered = true;
        enabled = true;
        redraw();
        return true;
    }
    bool disable() {
        std::lock_guard l(mtx);
        releaseAll();
        save();
        enabled = false; // callback stays registered but ignores touches
        redraw();
        for (auto &b : buttons) mm::unregisterModule("pojav.btn." + std::to_string(b.id));
        mm::unregisterModule("pojav.main");
        return true;
    }
    bool unload() { return true; }

private:
    ll::mod::NativeMod &mSelf;
};
} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM *javaVm, void *) {
    vm = javaVm;
    return JNI_VERSION_1_6;
}

PL_REGISTER_MOD(PojavMod, PojavMod::instance());
