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
#include <string>
#include <unordered_map>

using namespace geode::prelude;

namespace {
    using Clock = std::chrono::steady_clock;

    // Last time a REAL finger touch pressed / released the game screen.
    Clock::time_point g_lastHumanDown = Clock::time_point::min();
    Clock::time_point g_lastHumanUp   = Clock::time_point::min();

    // One dot per (button, player) while that button is held by a bot.
    std::unordered_map<int, Ref<CCDrawNode>> g_dots;

    // How far the dot currently is from its home spot (random walk).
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
        float radius, margin, heightPct, step, maxDrift;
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
        c.right     = m->getSettingValue<std::string>("dot-side") == "Right";
        c.color     = m->getSettingValue<ccColor4B>("dot-color");
        return c;
    }

    // Home spot of the dot, in game-screen coordinates.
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

    void spawnDot(int key) {
        auto pl = PlayLayer::get();
        if (!pl || !pl->m_uiLayer) {
            log::info("BCD: no PlayLayer/UILayer, cannot draw");
            return;
        }

        auto c   = readCfg();
        auto win = CCDirector::get()->getWinSize();

        // Move a tiny bit from the LAST position, never further than maxDrift from home.
        g_offset.x = std::clamp(g_offset.x + randRange(-c.step, c.step), -c.maxDrift, c.maxDrift);
        g_offset.y = std::clamp(g_offset.y + randRange(-c.step, c.step), -c.maxDrift, c.maxDrift);

        auto home = basePos(c, win);
        float x = std::clamp(home.x + g_offset.x, c.radius + 2.f, win.width  - c.radius - 2.f);
        float y = std::clamp(home.y + g_offset.y, c.radius + 2.f, win.height - c.radius - 2.f);

        auto dot = CCDrawNode::create();
        drawCircle(dot, ccp(0.f, 0.f), c.radius, c.color);
        dot->setPosition(ccp(x, y));
        dot->setZOrder(10000);
        pl->m_uiLayer->addChild(dot);

        g_dots[key] = dot;
        log::info("BCD: dot spawned at {}, {}", x, y);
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
            if (!g_dots.count(key)) spawnDot(key);
        } else {
            removeDot(key);
        }
    }

    bool inPlayLayer(PlayerObject* p) {
        auto pl = PlayLayer::get();
        return pl && (pl->m_player1 == p || pl->m_player2 == p);
    }
}

// ============================================================================
//  Preview + settings popup
// ============================================================================
class DotPreviewPopup : public geode::Popup {
protected:
    struct Row { const char* key; const char* label; float lo; float hi; };
    static inline const Row s_rows[5] = {
        {"dot-radius",     "Size",           3.f,  40.f},
        {"left-margin",    "Edge distance",  5.f, 120.f},
        {"dot-height",     "Height %",       5.f,  95.f},
        {"dot-drift-step", "Move per click", 0.f,  10.f},
        {"dot-drift-max",  "Wander area",    0.f,  60.f},
    };

    CCDrawNode*     m_draw    = nullptr;
    ButtonSprite*   m_sideSpr = nullptr;
    CCLabelBMFont*  m_values[5] = {};
    float           m_scale   = 1.f;

    bool init() {
        if (!Popup::init(420.f, 300.f)) return false;
        this->setTitle("Bot Click Dot Preview");

        auto win = CCDirector::get()->getWinSize();
        float pw = 190.f;
        float ph = pw * win.height / win.width;
        m_scale = pw / win.width;

        // Mini copy of the game screen
        auto screen = CCLayerColor::create(ccc4(18, 18, 28, 255), pw, ph);
        screen->ignoreAnchorPointForPosition(false);
        screen->setAnchorPoint({0.5f, 0.5f});
        m_mainLayer->addChildAtPosition(screen, Anchor::Center, ccp(-105.f, 30.f));

        m_draw = CCDrawNode::create();
        screen->addChild(m_draw);

        auto caption = CCLabelBMFont::create("Your screen", "bigFont.fnt");
        caption->setScale(0.3f);
        m_mainLayer->addChildAtPosition(caption, Anchor::Center, ccp(-105.f, 30.f + ph / 2.f + 8.f));

        // One slider per setting
        for (int i = 0; i < 5; i++) {
            float y = 98.f - static_cast<float>(i) * 42.f;
            auto const& row = s_rows[i];
            float cur = static_cast<float>(Mod::get()->getSettingValue<double>(row.key));

            auto label = CCLabelBMFont::create(row.label, "bigFont.fnt");
            label->setScale(0.35f);
            label->setAnchorPoint({0.f, 0.5f});
            m_mainLayer->addChildAtPosition(label, Anchor::Center, ccp(15.f, y + 14.f));

            auto val = CCLabelBMFont::create(fmt::format("{:.1f}", cur).c_str(), "bigFont.fnt");
            val->setScale(0.35f);
            val->setAnchorPoint({1.f, 0.5f});
            m_mainLayer->addChildAtPosition(val, Anchor::Center, ccp(195.f, y + 14.f));
            m_values[i] = val;

            auto slider = Slider::create(this, menu_selector(DotPreviewPopup::onSlider), 0.5f);
            slider->getThumb()->setTag(i);
            slider->setValue((cur - row.lo) / (row.hi - row.lo));
            m_mainLayer->addChildAtPosition(slider, Anchor::Center, ccp(105.f, y - 4.f));
        }

        // Side toggle
        bool right = Mod::get()->getSettingValue<std::string>("dot-side") == "Right";
        m_sideSpr = ButtonSprite::create(right ? "Right side" : "Left side");
        auto sideBtn = CCMenuItemSpriteExtra::create(
            m_sideSpr, this, menu_selector(DotPreviewPopup::onSide));
        sideBtn->setScale(0.75f);
        m_buttonMenu->addChildAtPosition(sideBtn, Anchor::Center, ccp(-105.f, -62.f));

        // Show how the dot wanders
        auto testSpr = ButtonSprite::create("Show wander");
        auto testBtn = CCMenuItemSpriteExtra::create(
            testSpr, this, menu_selector(DotPreviewPopup::onTest));
        testBtn->setScale(0.75f);
        m_buttonMenu->addChildAtPosition(testBtn, Anchor::Center, ccp(-105.f, -104.f));

        this->refresh(false);
        return true;
    }

    void refresh(bool trail) {
        auto c   = readCfg();
        auto win = CCDirector::get()->getWinSize();
        float s  = m_scale;

        m_draw->clear();

        auto b = basePos(c, win);
        float d = c.maxDrift;

        // Wander area
        if (d >= 0.5f) {
            CCPoint v[4] = {
                ccp((b.x - d) * s, (b.y - d) * s),
                ccp((b.x + d) * s, (b.y - d) * s),
                ccp((b.x + d) * s, (b.y + d) * s),
                ccp((b.x - d) * s, (b.y + d) * s),
            };
            ccColor4F fill   = {1.f, 1.f, 1.f, 0.10f};
            ccColor4F border = {1.f, 1.f, 1.f, 0.55f};
            m_draw->drawPolygon(v, 4, fill, 1.f, border, BorderAlignment::Center);
        }

        float rr = std::max(1.5f, c.radius * s);

        if (trail) {
            // Simulate 12 clicks in a row: faint = older, solid = newest.
            CCPoint off = ccp(0.f, 0.f);
            const int N = 12;
            for (int i = 0; i < N; i++) {
                off.x = std::clamp(off.x + randRange(-c.step, c.step), -d, d);
                off.y = std::clamp(off.y + randRange(-c.step, c.step), -d, d);
                float alpha = 0.15f + 0.85f * static_cast<float>(i + 1) / static_cast<float>(N);
                drawCircle(m_draw, ccp((b.x + off.x) * s, (b.y + off.y) * s), rr, c.color, alpha);
            }
        } else {
            drawCircle(m_draw, ccp(b.x * s, b.y * s), rr, c.color, 1.f);
        }
    }

    void onSlider(CCObject* sender) {
        auto thumb = static_cast<SliderThumb*>(sender);
        int i = thumb->getTag();
        if (i < 0 || i > 4) return;

        auto const& row = s_rows[i];
        float v = row.lo + thumb->getValue() * (row.hi - row.lo);
        v = std::round(v * 10.f) / 10.f;
        v = std::clamp(v, row.lo, row.hi);

        Mod::get()->setSettingValue<double>(row.key, v);
        m_values[i]->setString(fmt::format("{:.1f}", v).c_str());
        this->refresh(false);
    }

    void onSide(CCObject*) {
        bool right = Mod::get()->getSettingValue<std::string>("dot-side") == "Right";
        Mod::get()->setSettingValue<std::string>("dot-side", right ? "Left" : "Right");
        m_sideSpr->setString(right ? "Left side" : "Right side");
        this->refresh(false);
    }

    void onTest(CCObject*) {
        this->refresh(true);
    }

public:
    static DotPreviewPopup* create() {
        auto ret = new DotPreviewPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ============================================================================
//  Buttons that open the popup (main menu + pause screen)
// ============================================================================
static CCMenu* makePreviewButton(CCObject* target, SEL_MenuHandler cb) {
    auto menu = CCMenu::create();
    auto spr  = ButtonSprite::create("Dot");
    auto btn  = CCMenuItemSpriteExtra::create(spr, target, cb);
    menu->addChild(btn);
    auto win = CCDirector::get()->getWinSize();
    menu->setPosition(ccp(40.f, win.height - 22.f));
    menu->setScale(0.7f);
    menu->setZOrder(50);
    return menu;
}

class $modify(BCDMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        this->addChild(makePreviewButton(this, menu_selector(BCDMenuLayer::onBCDPreview)));
        return true;
    }
    void onBCDPreview(CCObject*) {
        if (auto p = DotPreviewPopup::create()) p->show();
    }
};

class $modify(BCDPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        this->addChild(makePreviewButton(this, menu_selector(BCDPauseLayer::onBCDPreview)));
    }
    void onBCDPreview(CCObject*) {
        if (auto p = DotPreviewPopup::create()) p->show();
    }
};

// ============================================================================
//  Detect REAL finger input (bots skip the touch path)
// ============================================================================
class $modify(BCDUILayer, UILayer) {
    bool ccTouchBegan(CCTouch* touch, CCEvent* event) {
        g_lastHumanDown = Clock::now();
        return UILayer::ccTouchBegan(touch, event);
    }
    void ccTouchEnded(CCTouch* touch, CCEvent* event) {
        g_lastHumanUp = Clock::now();
        UILayer::ccTouchEnded(touch, event);
    }
    void ccTouchCancelled(CCTouch* touch, CCEvent* event) {
        g_lastHumanUp = Clock::now();
        UILayer::ccTouchCancelled(touch, event);
    }
};

// Hook 1: button input at the game layer
class $modify(BCDGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        GJBaseGameLayer::handleButton(down, button, isPlayer1);

        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return; // ignore editor

        onButton("game", down, button, !isPlayer1);
    }
};

// Hook 2: button input at the player
class $modify(BCDPlayerObject, PlayerObject) {
    bool pushButton(PlayerButton button) {
        bool res = PlayerObject::pushButton(button);
        if (inPlayLayer(this)) onButton("player", true, static_cast<int>(button), m_isSecondPlayer);
        return res;
    }
    bool releaseButton(PlayerButton button) {
        bool res = PlayerObject::releaseButton(button);
        if (inPlayLayer(this)) onButton("player", false, static_cast<int>(button), m_isSecondPlayer);
        return res;
    }
};

// Cleanup
class $modify(BCDPlayLayer, PlayLayer) {
    void resetLevel() {
        clearDots();
        PlayLayer::resetLevel();
    }
    void onQuit() {
        clearDots();
        PlayLayer::onQuit();
    }
};
