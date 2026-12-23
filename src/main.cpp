#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/UILayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

namespace {
    using Clock = std::chrono::steady_clock;

    // Last time a REAL finger touch pressed / released the game screen.
    Clock::time_point g_lastHumanDown = Clock::time_point::min();
    Clock::time_point g_lastHumanUp   = Clock::time_point::min();

    // One dot per (button, player) while that button is held by a bot.
    std::unordered_map<int, Ref<CCNode>> g_dots;

    // How far the fallback dot is from its home spot (random walk).
    CCPoint g_offset = ccp(0.f, 0.f);

    std::mt19937& rng() {
        static std::mt19937 gen{std::random_device{}()};
        return gen;
    }

    float randRange(float lo, float hi) {
        if (hi <= lo) return lo;
        return std::uniform_real_distribution<float>(lo, hi)(rng());
    }

    // ---- Settings snapshot ------------------------------------------------
    struct DotCfg {
        float radius, margin, heightPct, step, maxDrift, opacity; // opacity 0..1
        bool right;
        ccColor4B color;
    };

    DotCfg readCfg() {
        auto m = Mod::get();
        DotCfg c;
        c.radius    = static_cast<float>(m->getSettingValue<double>("dot-radius"));
        c.margin    = static_cast<float>(m->getSettingValue<double>("left-margin"));
        c.heightPct = static_cast<float>(m->getSettingValue<double>("dot-height"));
        c.step      = static_cast<float>(m->getSettingValue<double>("dot-drift-step"));
        c.maxDrift  = static_cast<float>(m->getSettingValue<double>("dot-drift-max"));
        c.opacity   = static_cast<float>(m->getSettingValue<double>("dot-opacity")) / 100.f;
        c.right     = m->getSettingValue<std::string>("dot-side") == "Right";
        c.color     = m->getSettingValue<ccColor4B>("dot-color");
        return c;
    }

    // Home spot of the fallback dot, in game-screen coordinates.
    CCPoint basePos(DotCfg const& c, CCSize win) {
        float x = c.right ? win.width - c.margin : c.margin;
        x = c.right ? std::min(x, win.width - c.radius - 2.f)
                    : std::max(x, c.radius + 2.f);
        float y = win.height * c.heightPct / 100.f;
        return ccp(x, y);
    }

    // A real round dot (drawDot shows up as a square on some phones).
    void drawCircle(CCDrawNode* node, CCPoint center, float r, ccColor4B col, float alphaMul = 1.f) {
        constexpr int N = 40;
        CCPoint v[N];
        for (int i = 0; i < N; i++) {
            float a = 2.f * 3.14159265f * static_cast<float>(i) / static_cast<float>(N);
            v[i] = ccp(center.x + std::cos(a) * r, center.y + std::sin(a) * r);
        }
        ccColor4F f = ccc4FFromccc4B(col);
        f.a *= alphaMul;
        node->drawPolygon(v, N, f, 0.f, f, BorderAlignment::Center);
    }

    bool recent(Clock::time_point t) {
        if (t == Clock::time_point::min()) return false;
        auto ms = Mod::get()->getSettingValue<int64_t>("human-window-ms");
        return Clock::now() - t <= std::chrono::milliseconds(ms);
    }

    // ========================================================================
    //  Recorded finger data
    // ========================================================================
    struct Sample { float t, x, y; };   // ms since touch start, normalized x/y (0..1)
    struct Click  { std::vector<Sample> s; };

    std::vector<Click> g_loaded;                       // used when a bot plays
    std::vector<Click> g_take;                         // being recorded right now
    std::vector<Clock::time_point> g_takeStart;
    std::unordered_map<int, size_t> g_touchToClick;
    bool   g_recording = false;
    size_t g_clickIdx  = 0;                            // which recorded click the bot is on
    int    g_lastIdx   = -1;
    Clock::time_point g_lastSpawn = Clock::now() - std::chrono::seconds(10);

    std::string levelKey() {
        auto pl = PlayLayer::get();
        if (!pl || !pl->m_level) return "rec-none";
        int id = pl->m_level->m_levelID.value();
        if (id > 0) return fmt::format("rec-{}", id);
        std::string name = pl->m_level->m_levelName;
        return fmt::format("rec-local-{}", std::hash<std::string>{}(name));
    }

    std::string serialize(std::vector<Click> const& v) {
        std::string out = "BCD1\n";
        for (auto const& c : v) {
            out += fmt::format("C {}\n", c.s.size());
            for (auto const& p : c.s) {
                out += fmt::format("{} {:.4f} {:.4f}\n", static_cast<int>(p.t), p.x, p.y);
            }
        }
        return out;
    }

    std::vector<Click> parse(std::string const& text) {
        std::vector<Click> out;
        std::istringstream in(text);
        std::string tag;
        if (!(in >> tag) || tag != "BCD1") return out;
        while (in >> tag) {
            if (tag != "C") break;
            size_t n = 0;
            if (!(in >> n) || n > 5000) break;
            Click c;
            c.s.reserve(n);
            for (size_t i = 0; i < n; i++) {
                float t, x, y;
                if (!(in >> t >> x >> y)) return out;
                c.s.push_back({t, x, y});
            }
            if (!c.s.empty()) out.push_back(std::move(c));
            if (out.size() > 5000) break;
        }
        return out;
    }

    void loadRecording() {
        g_loaded = parse(Mod::get()->getSavedValue<std::string>(levelKey(), std::string()));
        log::info("BCD-REC: loaded {} recorded clicks", g_loaded.size());
    }

    void saveRecording() {
        Mod::get()->setSavedValue<std::string>(levelKey(), serialize(g_take));
        (void)Mod::get()->saveData();
    }

    // ========================================================================
    //  Dot that follows a recorded finger path
    // ========================================================================
    class FingerDot : public CCNode {
    protected:
        std::vector<Sample> m_path;
        CCSize m_win;
        float  m_r  = 10.f;
        float  m_ms = 0.f;

        CCPoint posAt(float ms) const {
            size_t n = m_path.size();
            float nx = m_path[0].x, ny = m_path[0].y;
            if (n > 1) {
                if (ms >= m_path.back().t) {
                    nx = m_path.back().x;
                    ny = m_path.back().y;
                } else {
                    for (size_t i = 1; i < n; i++) {
                        if (ms <= m_path[i].t) {
                            float t0 = m_path[i - 1].t, t1 = m_path[i].t;
                            float k = t1 > t0 ? (ms - t0) / (t1 - t0) : 1.f;
                            k = std::clamp(k, 0.f, 1.f);
                            nx = m_path[i - 1].x + (m_path[i].x - m_path[i - 1].x) * k;
                            ny = m_path[i - 1].y + (m_path[i].y - m_path[i - 1].y) * k;
                            break;
                        }
                    }
                }
            }
            float x = std::clamp(nx * m_win.width,  m_r + 2.f, m_win.width  - m_r - 2.f);
            float y = std::clamp(ny * m_win.height, m_r + 2.f, m_win.height - m_r - 2.f);
            return ccp(x, y);
        }

        bool init(Click const& c, DotCfg const& cfg, CCSize win) {
            if (!CCNode::init()) return false;
            m_path = c.s;
            m_win  = win;
            m_r    = cfg.radius;
            auto d = CCDrawNode::create();
            drawCircle(d, ccp(0.f, 0.f), cfg.radius, cfg.color, cfg.opacity);
            this->addChild(d);
            this->setPosition(posAt(0.f));
            this->scheduleUpdate();
            return true;
        }

        void update(float dt) override {
            m_ms += dt * 1000.f;
            this->setPosition(posAt(m_ms));
        }

    public:
        static FingerDot* create(Click const& c, DotCfg const& cfg, CCSize win) {
            auto ret = new FingerDot();
            if (ret->init(c, cfg, win)) {
                ret->autorelease();
                return ret;
            }
            delete ret;
            return nullptr;
        }
    };

    // ========================================================================
    //  Dots
    // ========================================================================
    void removeDot(int key) {
        auto it = g_dots.find(key);
        if (it == g_dots.end()) return;
        if (it->second) it->second->removeFromParent();
        g_dots.erase(it);
    }

    void clearDots() {
        for (auto& entry : g_dots) {
            if (entry.second) entry.second->removeFromParent();
        }
        g_dots.clear();
        g_lastHumanDown = Clock::time_point::min();
        g_lastHumanUp   = Clock::time_point::min();
    }

    void spawnDot(int key, int clickIdx) {
        auto pl = PlayLayer::get();
        if (!pl || !pl->m_uiLayer) {
            log::info("BCD: no PlayLayer/UILayer, cannot draw");
            return;
        }

        auto c   = readCfg();
        auto win = CCDirector::get()->getWinSize();

        CCNode* dot = nullptr;

        bool usePath = Mod::get()->getSettingValue<bool>("use-recorded-finger")
                    && clickIdx >= 0
                    && static_cast<size_t>(clickIdx) < g_loaded.size();
        if (usePath) {
            dot = FingerDot::create(g_loaded[static_cast<size_t>(clickIdx)], c, win);
        }

        if (!dot) {
            // No recording for this click: small drift from the last position.
            g_offset.x = std::clamp(g_offset.x + randRange(-c.step, c.step), -c.maxDrift, c.maxDrift);
            g_offset.y = std::clamp(g_offset.y + randRange(-c.step, c.step), -c.maxDrift, c.maxDrift);

            auto home = basePos(c, win);
            float x = std::clamp(home.x + g_offset.x, c.radius + 2.f, win.width  - c.radius - 2.f);
            float y = std::clamp(home.y + g_offset.y, c.radius + 2.f, win.height - c.radius - 2.f);

            auto d = CCDrawNode::create();
            drawCircle(d, ccp(0.f, 0.f), c.radius, c.color, c.opacity);
            d->setPosition(ccp(x, y));
            dot = d;
        }

        dot->setZOrder(10000);
        pl->m_uiLayer->addChild(dot);
        g_dots[key] = dot;
        log::info("BCD: dot spawned (click #{}, recorded path: {})", clickIdx, usePath);
    }

    // Called for every button press/release on a player in a real level.
    // Both input hooks call this; a second press while held is ignored.
    void onButton(const char* source, bool down, int button, bool secondPlayer) {
        bool human   = recent(down ? g_lastHumanDown : g_lastHumanUp);
        bool showAll = Mod::get()->getSettingValue<bool>("show-all-input");

        log::info("BCD[{}]: {} button={} p2={} human={} showAll={}",
                  source, down ? "press" : "release", button, secondPlayer, human, showAll);

        if (human && !showAll) return; // real player: no dot

        int key = (button << 1) | (secondPlayer ? 1 : 0);
        if (down) {
            if (!g_dots.count(key)) {
                // Mirrored two-player presses within 40 ms share one recorded click.
                auto now = Clock::now();
                int idx;
                if (g_lastIdx >= 0 && now - g_lastSpawn < std::chrono::milliseconds(40)) {
                    idx = g_lastIdx;
                } else {
                    idx = static_cast<int>(g_clickIdx++);
                }
                g_lastSpawn = now;
                g_lastIdx   = idx;
                spawnDot(key, idx);
            }
        } else {
            removeDot(key);
        }
    }

    bool inPlayLayer(PlayerObject* p) {
        auto pl = PlayLayer::get();
        return pl && (pl->m_player1 == p || pl->m_player2 == p);
    }

    // ========================================================================
    //  Recording UI (big prompt, REC bar, hide button)
    // ========================================================================
    enum class RecUI { Prompt, Idle, Recording, Collapsed };

    RecUI g_ui = RecUI::Idle;
    std::string g_msg;
    Ref<CCNode> g_uiRoot;
    Ref<CCLabelBMFont> g_label;

    void recStart();
    void recStop();
    void recNo();
    void recHide();
    void recShow();
    void recLayout();

    class RecHandler : public CCObject {
    public:
        void onRecord(CCObject*) { recStart(); }
        void onStop(CCObject*)   { recStop(); }
        void onNo(CCObject*)     { recNo(); }
        void onHide(CCObject*)   { recHide(); }
        void onShow(CCObject*)   { recShow(); }
    };

    Ref<RecHandler> g_handler;

    void recRefreshLabel() {
        if (g_ui == RecUI::Recording && g_label) {
            g_label->setString(fmt::format("REC  {} clicks", g_take.size()).c_str());
        }
    }

    void recLayout() {
        if (!g_uiRoot) return;
        g_uiRoot->removeAllChildrenWithCleanup(true);
        g_label = nullptr;

        auto win = CCDirector::get()->getWinSize();
        float cx = win.width / 2.f;
        float cy = win.height / 2.f;
        float top = win.height - 18.f;

        auto menu = CCMenu::create();
        menu->setPosition(ccp(0.f, 0.f));
        g_uiRoot->addChild(menu);

        auto addBtn = [&](const char* text, SEL_MenuHandler cb, float x, float y, float scale) {
            auto btn = CCMenuItemSpriteExtra::create(ButtonSprite::create(text), g_handler, cb);
            btn->setPosition(ccp(x, y));
            btn->setScale(scale);
            menu->addChild(btn);
        };
        auto addLabel = [&](std::string const& text, float x, float y, float scale, ccColor3B col) {
            g_label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
            g_label->setPosition(ccp(x, y));
            g_label->setScale(scale);
            g_label->setColor(col);
            g_uiRoot->addChild(g_label);
        };

        switch (g_ui) {
            case RecUI::Prompt:
                addBtn("Record this attempt?", menu_selector(RecHandler::onRecord), cx, cy + 10.f, 1.2f);
                addBtn("No thanks", menu_selector(RecHandler::onNo),   cx - 70.f, cy - 40.f, 0.6f);
                addBtn("Hide",      menu_selector(RecHandler::onHide), cx + 70.f, cy - 40.f, 0.6f);
                break;
            case RecUI::Idle:
                addBtn("REC",  menu_selector(RecHandler::onRecord), cx - 30.f, top, 0.5f);
                addBtn("Hide", menu_selector(RecHandler::onHide),   cx + 30.f, top, 0.5f);
                if (!g_msg.empty()) addLabel(g_msg, cx, top - 24.f, 0.32f, ccc3(255, 255, 255));
                break;
            case RecUI::Recording:
                addLabel(fmt::format("REC  {} clicks", g_take.size()), cx - 50.f, top, 0.4f, ccc3(255, 70, 70));
                addBtn("Stop", menu_selector(RecHandler::onStop), cx + 50.f,  top, 0.5f);
                addBtn("Hide", menu_selector(RecHandler::onHide), cx + 100.f, top, 0.5f);
                break;
            case RecUI::Collapsed:
                addBtn(g_recording ? "REC" : "R", menu_selector(RecHandler::onShow), cx, win.height - 14.f, 0.35f);
                break;
        }
    }

    void recBuildUI(PlayLayer* pl) {
        if (g_uiRoot) {
            g_uiRoot->removeFromParent();
            g_uiRoot = nullptr;
        }
        g_recording = false;
        g_take.clear();
        g_takeStart.clear();
        g_touchToClick.clear();
        g_msg.clear();

        auto m = Mod::get();
        if (!m->getSettingValue<bool>("enable-recording")) return;
        if (m->getSettingValue<bool>("hide-record-ui")) return;
        if (!pl || !pl->m_uiLayer) return;

        if (!g_handler) g_handler = new RecHandler();

        g_uiRoot = CCNode::create();
        g_uiRoot->setZOrder(9500);
        pl->m_uiLayer->addChild(g_uiRoot);

        g_ui = RecUI::Prompt;   // big "Record this attempt?" button; nothing records until pressed
        recLayout();
    }

    void recDestroyUI() {
        g_recording = false;
        g_take.clear();
        g_takeStart.clear();
        g_touchToClick.clear();
        if (g_uiRoot) {
            g_uiRoot->removeFromParent();
            g_uiRoot = nullptr;
        }
        g_label = nullptr;
    }

    void recStart() {
        g_take.clear();
        g_takeStart.clear();
        g_touchToClick.clear();
        g_recording = true;
        g_msg.clear();
        g_ui = RecUI::Recording;
        recLayout();
    }

    // Save the take (called by Stop and when the level is completed).
    void recFinish() {
        if (!g_recording) return;
        g_recording = false;
        g_touchToClick.clear();
        if (!g_take.empty()) {
            g_loaded = g_take;
            saveRecording();
            g_msg = fmt::format("Saved {} clicks for this level", g_take.size());
        } else {
            g_msg = "Nothing recorded";
        }
        g_take.clear();
        g_takeStart.clear();
        g_ui = RecUI::Idle;
        recLayout();
    }

    // Throw the take away (death / restart).
    void recDiscard(std::string const& msg) {
        if (!g_recording) return;
        g_recording = false;
        g_take.clear();
        g_takeStart.clear();
        g_touchToClick.clear();
        g_msg = msg;
        g_ui = RecUI::Idle;
        recLayout();
    }

    void recStop() { recFinish(); }
    void recNo()   { g_ui = RecUI::Idle; recLayout(); }
    void recHide() { g_ui = RecUI::Collapsed; recLayout(); }
    void recShow() { g_ui = g_recording ? RecUI::Recording : RecUI::Idle; recLayout(); }

    // phase: 0 = touch began, 1 = moved, 2 = ended / cancelled
    void recTouch(CCTouch* t, int phase) {
        if (!g_recording || !PlayLayer::get()) return;

        auto win = CCDirector::get()->getWinSize();
        auto p   = t->getLocation();
        float nx = p.x / win.width;
        float ny = p.y / win.height;
        int id   = t->getID();
        auto now = Clock::now();

        if (phase == 0) {
            if (g_take.size() >= 3000) return;
            Click c;
            c.s.push_back({0.f, nx, ny});
            g_take.push_back(std::move(c));
            g_takeStart.push_back(now);
            g_touchToClick[id] = g_take.size() - 1;
            recRefreshLabel();
            return;
        }

        auto it = g_touchToClick.find(id);
        if (it == g_touchToClick.end()) return;

        auto& c = g_take[it->second];
        float ms = std::chrono::duration<float, std::milli>(now - g_takeStart[it->second]).count();

        if (c.s.size() < 4000 && !(phase == 1 && ms - c.s.back().t < 16.f)) {
            c.s.push_back({ms, nx, ny});
        }
        if (phase == 2) g_touchToClick.erase(it);
    }
}

// ============================================================================
//  Preview + settings popup
// ============================================================================
class DotPreviewPopup : public geode::Popup {
protected:
    struct Row { const char* key; const char* label; float lo; float hi; };
    static constexpr int ROWS = 6;
    static inline const Row s_rows[ROWS] = {
        {"dot-radius",     "Size",           3.f,  40.f},
        {"dot-opacity",    "Opacity %",      5.f, 100.f},
        {"left-margin",    "Edge distance",  5.f, 120.f},
        {"dot-height",     "Height %",       5.f,  95.f},
        {"dot-drift-step", "Move per click", 0.f,  10.f},
        {"dot-drift-max",  "Wander area",    0.f,  60.f},
    };

    CCDrawNode*     m_draw    = nullptr;
    ButtonSprite*   m_sideSpr = nullptr;
    CCLabelBMFont*  m_values[ROWS] = {};
    float           m_scale   = 1.f;

    bool init() {
        if (!Popup::init(420.f, 300.f)) return false;
        this->setTitle
("Bot Click Dot Preview");
