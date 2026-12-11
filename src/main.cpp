// MultiKey - standalone LeviLauncher native mod (Minecraft Bedrock, Android)
//
// Kya karta hai: attack/destroy (left click) aur use/place (right click) ke liye
// mod menu se 3-3 extra keys set karne deta hai. Key dabane par asli mouse click
// jaisa MotionEvent game ki Activity ko bheja jata hai.
//
// v1.1.0: AutoClicker add kiya. Mod menu me 2 keybinds: "Auto Left Click" aur
// "Auto Right Click". Key dabake rakho = 10-13 CPS (random) se auto click.
// Chodo = ruk jata hai.
//
// Ye mod game ke signatures/hooks use NAHI karta, isliye Minecraft update se
// kam tootta hai. Sirf launcher ke Java classes aur pl::input API par nirbhar hai.

#include <pl/Input.hpp>
#include <pl/Logger.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#include <nlohmann/json.hpp>

#include <jni.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>

namespace multikey {

// package_mcmod.py manifest ke liye in 4 lines ko padhta hai. Format mat badalna.
inline constexpr std::string_view Name = "MultiKey";
inline constexpr std::string_view Author = "KrishGZX";
inline constexpr std::string_view Description = "Extra keys for attack/destroy and use/place, plus auto clicker.";
inline constexpr std::string_view Version = "1.1.0";

namespace {

constexpr const char* kModuleId = "multikey.MultiKey";
constexpr const char* kOnlyInGameplayKey = "onlyInGameplay";
constexpr const char* kAttackKeyNames[3] = {"attackDestroyKey1", "attackDestroyKey2", "attackDestroyKey3"};
constexpr const char* kUseKeyNames[3] = {"usePlaceKey1", "usePlaceKey2", "usePlaceKey3"};
constexpr const char* kAttackLabels[3] = {"Attack Destroy Key 1", "Attack Destroy Key 2", "Attack Destroy Key 3"};
constexpr const char* kUseLabels[3] = {"Use Place Key 1", "Use Place Key 2", "Use Place Key 3"};

// Auto clicker keybinds (hold karke rakho)
constexpr const char* kAutoLeftKeyName = "autoLeftClickKey";
constexpr const char* kAutoRightKeyName = "autoRightClickKey";
constexpr const char* kAutoLeftLabel = "Auto Left Click (hold)";
constexpr const char* kAutoRightLabel = "Auto Right Click (hold)";

// Auto clicker speed: har click par random CPS is range me se
constexpr double kMinCps = 10.0;
constexpr double kMaxCps = 13.0;

constexpr jint kActionDown = 0;
constexpr jint kActionUp = 1;
constexpr jint kButtonPress = 11;
constexpr jint kButtonRelease = 12;
constexpr jint kSourceMouse = 0x00002002;
constexpr jint kToolTypeMouse = 3;

struct JniCache {
    bool ready = false;
    jclass manager{}, activityCls{}, windowCls{}, viewCls{}, clock{}, motion{}, props{}, coords{}, input{};
    jmethodID managerGet{}, activityTouch{}, activityGeneric{}, getWindow{}, getDecor{};
    jmethodID viewWidth{}, viewHeight{}, uptime{}, obtain{}, recycle{}, setActionButton{};
    jmethodID propsCtor{}, coordsCtor{}, hudOpen{}, menuOpen{}, pauseOpen{};
    jfieldID activityField{}, propId{}, propTool{}, coordX{}, coordY{}, coordPressure{}, coordSize{};
} J;

pl::log::Logger& logger() {
    return pl::log::Logger::getOrCreate("MultiKey");
}

int parseKey(const std::string& text) {
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str()) return 0;
    return static_cast<int>(std::max(0L, value));
}

} // namespace

class MultiKey {
public:
    static MultiKey& get() {
        static MultiKey instance;
        return instance;
    }

    bool load(JavaVM* vm, std::string modId, std::filesystem::path configDir);
    bool enable();
    bool disable();
    bool unload();

    void setModuleEnabled(bool value);
    void setConfigValue(std::string_view key, std::string_view value);
    bool onKey(int keyCode, bool isDown);

private:
    struct Action {
        int button = 0;
        std::array<int, 3> keys{};
        std::set<int> held;
        bool injectedDown = false;
    };

    struct AutoClick {
        int button = 0;
        int key = 0;
        bool keyHeld = false;            // sirf m_mutex ke andar use hota hai
        std::atomic_bool active{false};  // worker thread ko batata hai chalna hai ya nahi
        std::atomic<int> generation{0};  // purana thread nayi press par khud band ho jaye
    };

    MultiKey() {
        m_attack.button = 1;
        m_use.button = 2;
        m_autoLeft.button = 1;
        m_autoRight.button = 2;
    }

    static bool launcherContext();
    void initJni(JavaVM* vm);
    bool gameplayScreen();
    bool inject(int button, bool down);
    void releaseAll();
    void loadConfigFile();
    void saveConfigFile();
    bool tryRegisterMenu();
    void startMenuRetry();
    bool onAutoKey(AutoClick& ac, bool isDown);
    void autoClickLoop(AutoClick& ac, int generation);

    JavaVM* m_vm = nullptr;
    std::string m_modId;
    std::filesystem::path m_configPath;

    Action m_attack;
    Action m_use;
    AutoClick m_autoLeft;
    AutoClick m_autoRight;
    std::mutex m_mutex;
    std::atomic<long long> m_downTimes[3]{}; // index = button (1 left, 2 right)

    std::atomic_bool m_inLauncher{false};
    std::atomic_bool m_running{false};
    std::atomic_bool m_moduleEnabled{true};
    std::atomic_bool m_onlyInGameplay{true};
    std::atomic_bool m_keyRegistered{false};
    std::atomic_bool m_menuRegistered{false};
    std::atomic_bool m_retrying{false};
};

namespace {

void onToggleCallback(std::string_view, bool enabled) {
    MultiKey::get().setModuleEnabled(enabled);
}

void onConfigCallback(std::string_view, std::string_view key, std::string_view value) {
    MultiKey::get().setConfigValue(key, value);
}

void onKeybindCallback(std::string_view, std::string_view, bool) {
    // Keys hum apne key callback se sambhalte hain, yahan kuch nahi karna
}

} // namespace

bool MultiKey::launcherContext() {
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return false;
    char command[256]{};
    const auto size = read(fd, command, sizeof(command) - 1);
    close(fd);
    if (size <= 0) return false;
    return std::strcmp(command, "org.levimc.launcher") == 0
        || std::strcmp(command, "org.levimc.launcher:minecraft") == 0
        || std::strcmp(command, "com.mojang.minecraftpe") == 0;
}

void MultiKey::initJni(JavaVM* vm) {
    m_vm = vm;
    if (!vm || J.ready) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    const auto status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    } else if (status != JNI_OK) {
        return;
    }
    if (!env) return;

    auto cls = [&](const char* name) -> jclass {
        jclass local = env->FindClass(name);
        if (!local) {
            env->ExceptionClear();
            return nullptr;
        }
        auto global = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        return global;
    };

    J.manager = cls("org/levimc/launcher/core/mods/inbuilt/overlay/InbuiltOverlayManager");
    J.activityCls = cls("android/app/Activity");
    J.windowCls = cls("android/view/Window");
    J.viewCls = cls("android/view/View");
    J.clock = cls("android/os/SystemClock");
    J.motion = cls("android/view/MotionEvent");
    J.props = cls("android/view/MotionEvent$PointerProperties");
    J.coords = cls("android/view/MotionEvent$PointerCoords");
    J.input = cls("org/levimc/launcher/preloader/PreloaderInput"); // optional

    bool ok = J.manager && J.activityCls && J.windowCls && J.viewCls && J.clock && J.motion && J.props && J.coords;
    if (ok) {
        J.managerGet = env->GetStaticMethodID(J.manager, "getInstance",
            "()Lorg/levimc/launcher/core/mods/inbuilt/overlay/InbuiltOverlayManager;");
        J.activityField = env->GetFieldID(J.manager, "activity", "Landroid/app/Activity;");
        J.activityTouch = env->GetMethodID(J.activityCls, "dispatchTouchEvent", "(Landroid/view/MotionEvent;)Z");
        J.activityGeneric = env->GetMethodID(J.activityCls, "dispatchGenericMotionEvent", "(Landroid/view/MotionEvent;)Z");
        J.getWindow = env->GetMethodID(J.activityCls, "getWindow", "()Landroid/view/Window;");
        J.getDecor = env->GetMethodID(J.windowCls, "getDecorView", "()Landroid/view/View;");
        J.viewWidth = env->GetMethodID(J.viewCls, "getWidth", "()I");
        J.viewHeight = env->GetMethodID(J.viewCls, "getHeight", "()I");
        J.uptime = env->GetStaticMethodID(J.clock, "uptimeMillis", "()J");
        J.obtain = env->GetStaticMethodID(J.motion, "obtain",
            "(JJII[Landroid/view/MotionEvent$PointerProperties;[Landroid/view/MotionEvent$PointerCoords;IIFFIIII)Landroid/view/MotionEvent;");
        J.recycle = env->GetMethodID(J.motion, "recycle", "()V");
        J.propsCtor = env->GetMethodID(J.props, "<init>", "()V");
        J.coordsCtor = env->GetMethodID(J.coords, "<init>", "()V");
        J.propId = env->GetFieldID(J.props, "id", "I");
        J.propTool = env->GetFieldID(J.props, "toolType", "I");
        J.coordX = env->GetFieldID(J.coords, "x", "F");
        J.coordY = env->GetFieldID(J.coords, "y", "F");
        J.coordPressure = env->GetFieldID(J.coords, "pressure", "F");
        J.coordSize = env->GetFieldID(J.coords, "size", "F");
        ok = J.managerGet && J.activityField && J.activityTouch && J.activityGeneric && J.getWindow &&
             J.getDecor && J.viewWidth && J.viewHeight && J.uptime && J.obtain && J.recycle &&
             J.propsCtor && J.coordsCtor && J.propId && J.propTool && J.coordX && J.coordY &&
             J.coordPressure && J.coordSize;
        if (env->ExceptionCheck()) env->ExceptionClear();

        // optional methods (pehle se clear kiya hua exception ke baad)
        J.setActionButton = env->GetMethodID(J.motion, "setActionButton", "(I)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (J.input) {
            J.hudOpen = env->GetStaticMethodID(J.input, "isHudScreenOpen", "()Z");
            if (env->ExceptionCheck()) env->ExceptionClear();
            J.menuOpen = env->GetStaticMethodID(J.input, "isShowingMenu", "()Z");
            if (env->ExceptionCheck()) env->ExceptionClear();
            J.pauseOpen = env->GetStaticMethodID(J.input, "isPauseMenuOpen", "()Z");
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();

    J.ready = ok;
    if (!ok) logger().error("MultiKey: Java classes/methods not found, click injection disabled");
    if (attached) vm->DetachCurrentThread();
}

bool MultiKey::load(JavaVM* vm, std::string modId, std::filesystem::path configDir) {
    m_modId = std::move(modId);
    m_configPath = configDir / "config.json";
    if (!launcherContext()) return true; // dusre process me kuch nahi karna
    m_inLauncher = true;
    initJni(vm);
    loadConfigFile();
    return true;
}

bool MultiKey::enable() {
    m_running = true;
    if (!m_inLauncher) return true;
    if (!m_keyRegistered.exchange(true)) {
        pl::input::registerKeyCallback([](const pl::input::KeyEvent& event) {
            return MultiKey::get().onKey(event.keyCode, event.isKeyDown);
        });
    }
    if (!tryRegisterMenu()) startMenuRetry();
    return true;
}

bool MultiKey::disable() {
    m_running = false;
    releaseAll();
    saveConfigFile();
    return true;
}

bool MultiKey::unload() {
    return disable();
}

void MultiKey::setModuleEnabled(bool value) {
    m_moduleEnabled = value;
    if (!value) releaseAll();
    saveConfigFile();
}

void MultiKey::setConfigValue(std::string_view key, std::string_view value) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::string text(value);
        if (key == kOnlyInGameplayKey) {
            m_onlyInGameplay = (text == "true");
        } else if (key == kAutoLeftKeyName) {
            m_autoLeft.key = parseKey(text);
        } else if (key == kAutoRightKeyName) {
            m_autoRight.key = parseKey(text);
        } else {
            for (int i = 0; i < 3; ++i) {
                if (key == kAttackKeyNames[i]) m_attack.keys[i] = parseKey(text);
                else if (key == kUseKeyNames[i]) m_use.keys[i] = parseKey(text);
            }
        }
    }
    saveConfigFile();
}

bool MultiKey::tryRegisterMenu() {
    if (m_menuRegistered) return true;

    std::array<int, 3> attack{};
    std::array<int, 3> use{};
    int autoLeft = 0;
    int autoRight = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        attack = m_attack.keys;
        use = m_use.keys;
        autoLeft = m_autoLeft.key;
        autoRight = m_autoRight.key;
    }

    pl::modmenu::ModuleBuilder builder(std::string(kModuleId), "MultiKey");
    builder.description("Extra keys for attack/destroy and use/place, plus auto clicker (10-13 CPS).")
        .modId(m_modId)
        .defaultEnabled(m_moduleEnabled.load())
        .hideInHudEditor(true)
        .onToggle(onToggleCallback)
        .onConfigChanged(onConfigCallback)
        .onKeybind(onKeybindCallback);

    for (int i = 0; i < 3; ++i) {
        builder.config(kAttackKeyNames[i], kAttackLabels[i], pl::modmenu::ConfigType::Keybind,
                       std::to_string(attack[i]), "", "", "");
    }
    for (int i = 0; i < 3; ++i) {
        builder.config(kUseKeyNames[i], kUseLabels[i], pl::modmenu::ConfigType::Keybind,
                       std::to_string(use[i]), "", "", "");
    }
    builder.config(kAutoLeftKeyName, kAutoLeftLabel, pl::modmenu::ConfigType::Keybind,
                   std::to_string(autoLeft), "", "", "");
    builder.config(kAutoRightKeyName, kAutoRightLabel, pl::modmenu::ConfigType::Keybind,
                   std::to_string(autoRight), "", "", "");
    builder.config(kOnlyInGameplayKey, "Only In Gameplay", pl::modmenu::ConfigType::Toggle,
                   m_onlyInGameplay.load() ? "true" : "false", "", "", "");

    if (builder.registerModule()) {
        m_menuRegistered = true;
        return true;
    }
    return false;
}

void MultiKey::startMenuRetry() {
    if (m_retrying.exchange(true)) return;
    logger().error("MultiKey: menu registration not ready yet, retrying in background");
    std::thread([this] {
        for (int i = 0; i < 60 && !m_menuRegistered; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (tryRegisterMenu()) break;
        }
        if (!m_menuRegistered) logger().error("MultiKey: menu registration failed");
        m_retrying = false;
    }).detach();
}

void MultiKey::loadConfigFile() {
    std::ifstream file(m_configPath);
    if (!file) return;
    try {
        nlohmann::json j = nlohmann::json::parse(file);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (j.contains("enabled") && j["enabled"].is_boolean()) m_moduleEnabled = j["enabled"].get<bool>();
        if (j.contains(kOnlyInGameplayKey) && j[kOnlyInGameplayKey].is_boolean()) {
            m_onlyInGameplay = j[kOnlyInGameplayKey].get<bool>();
        }
        for (int i = 0; i < 3; ++i) {
            if (j.contains(kAttackKeyNames[i]) && j[kAttackKeyNames[i]].is_number_integer()) {
                m_attack.keys[i] = std::max(0, j[kAttackKeyNames[i]].get<int>());
            }
            if (j.contains(kUseKeyNames[i]) && j[kUseKeyNames[i]].is_number_integer()) {
                m_use.keys[i] = std::max(0, j[kUseKeyNames[i]].get<int>());
            }
        }
        if (j.contains(kAutoLeftKeyName) && j[kAutoLeftKeyName].is_number_integer()) {
            m_autoLeft.key = std::max(0, j[kAutoLeftKeyName].get<int>());
        }
        if (j.contains(kAutoRightKeyName) && j[kAutoRightKeyName].is_number_integer()) {
            m_autoRight.key = std::max(0, j[kAutoRightKeyName].get<int>());
        }
    } catch (...) {
        logger().error("MultiKey: config.json could not be read, using defaults");
    }
}

void MultiKey::saveConfigFile() {
    if (m_configPath.empty()) return;
    nlohmann::json j;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        j["enabled"] = m_moduleEnabled.load();
        j[kOnlyInGameplayKey] = m_onlyInGameplay.load();
        for (int i = 0; i < 3; ++i) {
            j[kAttackKeyNames[i]] = m_attack.keys[i];
            j[kUseKeyNames[i]] = m_use.keys[i];
        }
        j[kAutoLeftKeyName] = m_autoLeft.key;
        j[kAutoRightKeyName] = m_autoRight.key;
    }
    std::error_code ec;
    std::filesystem::create_directories(m_configPath.parent_path(), ec);
    std::ofstream file(m_configPath);
    if (file) file << j.dump(2);
}

bool MultiKey::gameplayScreen() {
    if (!m_onlyInGameplay) return true;
    if (!J.ready || !J.input || !J.hudOpen || !m_vm) return true; // check available nahi: allow
    JNIEnv* env = nullptr;
    if (m_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) return true;

    auto call = [&](jmethodID method) -> bool {
        if (!method) return false;
        const bool value = env->CallStaticBooleanMethod(J.input, method);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return false;
        }
        return value;
    };

    const bool hud = J.hudOpen ? env->CallStaticBooleanMethod(J.input, J.hudOpen) : true;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return true;
    }
    return hud && !call(J.menuOpen) && !call(J.pauseOpen);
}

bool MultiKey::onAutoKey(AutoClick& ac, bool isDown) {
    if (!isDown) {
        // Release hamesha process karo, warna auto click atak jayega
        if (!ac.keyHeld) return false;
        ac.keyHeld = false;
        ac.active = false;
        return true;
    }

    if (ac.keyHeld) return true; // auto-repeat, ignore

    // Band ho ya chat/inventory/menu khula ho to key ko normal chalne do
    if (!m_running || !m_moduleEnabled || !gameplayScreen()) return false;

    ac.keyHeld = true;
    ac.active = true;
    const int gen = ++ac.generation;
    std::thread([this, &ac, gen] { autoClickLoop(ac, gen); }).detach();
    return true;
}

void MultiKey::autoClickLoop(AutoClick& ac, int generation) {
    // Is background thread ko JVM se attach karna zaroori hai (inject/gameplayScreen GetEnv use karte hain)
    bool attached = false;
    if (m_vm) {
        JNIEnv* env = nullptr;
        if (m_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
            attached = (m_vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
        }
    }

    std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<double> cpsDist(kMinCps, kMaxCps);
    std::uniform_int_distribution<int> holdDist(20, 35); // ms, click kitni der dabi rahe

    auto alive = [&] {
        return ac.active.load() && ac.generation.load() == generation && m_running.load() && m_moduleEnabled.load();
    };

    while (alive()) {
        const auto start = std::chrono::steady_clock::now();
        const double cps = cpsDist(rng);
        const auto interval = std::chrono::microseconds(static_cast<long long>(1000000.0 / cps));

        if (gameplayScreen()) {
            inject(ac.button, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(holdDist(rng)));
            inject(ac.button, false); // down gaya to up hamesha jayega
        }

        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (elapsed < interval) std::this_thread::sleep_for(interval - elapsed);
    }

    if (attached) m_vm->DetachCurrentThread();
}

bool MultiKey::onKey(int keyCode, bool isDown) {
    if (keyCode <= 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);

    // Auto clicker keys pehle check hote hain
    for (AutoClick* ac : {&m_autoLeft, &m_autoRight}) {
        if (ac->key > 0 && ac->key == keyCode) return onAutoKey(*ac, isDown);
    }

    Action* action = nullptr;
    for (Action* candidate : {&m_attack, &m_use}) {
        if (std::find(candidate->keys.begin(), candidate->keys.end(), keyCode) != candidate->keys.end()) {
            action = candidate;
            break;
        }
    }
    if (!action) return false;

    if (!isDown) {
        // Release hamesha process karo, warna click atak jayega
        if (action->held.erase(keyCode) == 0) return false;
        if (action->held.empty() && action->injectedDown) {
            action->injectedDown = false;
            inject(action->button, false);
        }
        return true;
    }

    if (action->held.count(keyCode)) return true; // auto-repeat, ignore

    // Band ho ya chat/inventory/menu khula ho to key ko normal chalne do
    if (!m_running || !m_moduleEnabled || !gameplayScreen()) return false;

    action->held.insert(keyCode);
    if (action->injectedDown) { // har nayi key press = naya click
        inject(action->button, false);
        action->injectedDown = false;
    }
    action->injectedDown = inject(action->button, true);
    return true;
}

void MultiKey::releaseAll() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (Action* action : {&m_attack, &m_use}) {
        action->held.clear();
        if (action->injectedDown) {
            action->injectedDown = false;
            inject(action->button, false);
        }
    }
    for (AutoClick* ac : {&m_autoLeft, &m_autoRight}) {
        ac->keyHeld = false;
        ac->active = false; // worker thread khud ruk jayega
    }
}

bool MultiKey::inject(int button, bool down) {
    if (!J.ready || !m_vm || button < 1 || button > 2) return false;

    JNIEnv* env = nullptr;
    if (m_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) return false;
    if (env->PushLocalFrame(32) != JNI_OK) {
        env->ExceptionClear();
        return false;
    }

    auto failed = [&]() {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return true;
        }
        return false;
    };

    bool ok = false;
    do {
        jobject manager = env->CallStaticObjectMethod(J.manager, J.managerGet);
        if (failed() || !manager) break;
        jobject activity = env->GetObjectField(manager, J.activityField);
        if (failed() || !activity) break;
        jobject window = env->CallObjectMethod(activity, J.getWindow);
        if (failed() || !window) break;
        jobject decor = env->CallObjectMethod(window, J.getDecor);
        if (failed() || !decor) break;

        const float x = env->CallIntMethod(decor, J.viewWidth) / 2.0f;
        const float y = env->CallIntMethod(decor, J.viewHeight) / 2.0f;
        if (failed()) break;

        jobjectArray propsArray = env->NewObjectArray(1, J.props, nullptr);
        jobjectArray coordsArray = env->NewObjectArray(1, J.coords, nullptr);
        jobject prop = env->NewObject(J.props, J.propsCtor);
        jobject coord = env->NewObject(J.coords, J.coordsCtor);
        if (failed() || !propsArray || !coordsArray || !prop || !coord) break;
        env->SetIntField(prop, J.propId, 0);
        env->SetIntField(prop, J.propTool, kToolTypeMouse);
        env->SetFloatField(coord, J.coordX, x);
        env->SetFloatField(coord, J.coordY, y);
        env->SetFloatField(coord, J.coordPressure, down ? 1.0f : 0.0f);
        env->SetFloatField(coord, J.coordSize, 1.0f);
        env->SetObjectArrayElement(propsArray, 0, prop);
        env->SetObjectArrayElement(coordsArray, 0, coord);

        const jlong now = env->CallStaticLongMethod(J.clock, J.uptime);
        if (down) m_downTimes[button] = now; // har button ka apna downTime (left/right auto clicker saath chal sakte hain)
        const jlong downTime = static_cast<jlong>(m_downTimes[button].load());

        auto send = [&](jint action, jint buttonState, jint actionButton, bool generic) -> bool {
            jobject event = env->CallStaticObjectMethod(J.motion, J.obtain,
                downTime, now, action, 1, propsArray, coordsArray,
                0, buttonState, 1.0f, 1.0f, 0, 0, kSourceMouse, 0);
            if (failed() || !event) return false;
            if (J.setActionButton && actionButton != 0) {
                env->CallVoidMethod(event, J.setActionButton, actionButton);
                if (failed()) return false;
            }
            env->CallBooleanMethod(activity, generic ? J.activityGeneric : J.activityTouch, event);
            const bool dispatchFailed = failed();
            env->CallVoidMethod(event, J.recycle);
            failed();
            return !dispatchFailed;
        };

        // Asli mouse jaisa sequence: DOWN -> BUTTON_PRESS ... BUTTON_RELEASE -> UP
        if (down) {
            ok = send(kActionDown, button, 0, false) && send(kButtonPress, button, button, true);
        } else {
            ok = send(kButtonRelease, 0, button, true) && send(kActionUp, 0, 0, false);
        }
    } while (false);

    env->PopLocalFrame(nullptr);
    if (!ok) logger().error("MultiKey: click injection failed");
    return ok;
}

} // namespace multikey

class MultiKeyMod {
public:
    static MultiKeyMod& instance() {
        static MultiKeyMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext& context) {
        return multikey::MultiKey::get().load(
            context.javaVm(), std::string(context.id()), std::filesystem::path(context.configDir()));
    }
    bool enable(pl::mod::ModContext&) { return multikey::MultiKey::get().enable(); }
    bool disable(pl::mod::ModContext&) { return multikey::MultiKey::get().disable(); }
    bool unload(pl::mod::ModContext&) { return multikey::MultiKey::get().unload(); }
};

PL_REGISTER_MOD(MultiKeyMod, MultiKeyMod::instance())
