#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/UILayer.hpp>

#include <algorithm>
#include <chrono>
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

    std::mt19937& rng() {
        static std::mt19937 gen{std::random_device{}()};
        return gen;
    }

    float randRange(float lo, float hi) {
        if (hi <= lo) return lo;
        return std::uniform_real_distribution<float>(lo, hi)(rng());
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

        auto mod     = Mod::get();
        float radius = static_cast<float>(mod->getSettingValue<double>("dot-radius"));
        float jitter = static_cast<float>(mod->getSettingValue<double>("dot-jitter"));
        float margin = static_cast<float>(mod->getSettingValue<double>("left-margin"));
        auto color   = mod->getSettingValue<ccColor4B>("dot-color");
        bool right   = mod->getSettingValue<std::string>("dot-side") == "Right";

        auto win = CCDirector::get()->getWinSize();

        // Several small zones down the chosen edge; each click picks one,
        // then wanders a little inside it.
        static constexpr float zones[] = {0.30f, 0.40f, 0.50f, 0.60f, 0.70f};
        int zone = std::uniform_int_distribution<int>(0, 4)(rng());

        float x;
        if (right) {
            x = win.width - margin + randRange(-jitter, jitter);
            x = std::min(x, win.width - radius - 2.f);
        } else {
            x = margin + randRange(-jitter, jitter);
            x = std::max(x, radius + 2.f);
        }
        float y = win.height * zones[zone] + randRange(-jitter, jitter);

        auto dot = CCDrawNode::create();
        dot->drawDot(ccp(0.f, 0.f), radius, ccc4FFromccc4B(color));
        dot->setPosition(ccp(x, y));
        dot->setZOrder(10000);
        pl->m_uiLayer->addChild(dot);

        g_dots[key] = dot;
        log::info("BCD: dot spawned at {}, {}", x, y);
    }

    // Called for every button press/release in a real level.
    // Both hooks below call this; a second press while held is ignored.
    void onButton(const char* source, bool down, int button, bool secondPlayer) {
        bool human   = recent(down ? g_lastHumanDown : g_lastHumanUp);
        bool showAll = Mod::get()->getSettingValue<bool>("show-all-input");

        log::info("BCD[{}]: {} button={} p2={} human={} showAll={}",
                  source, down ? "press" : "release", button, secondPlayer, human, showAll);

        if (human && !showAll) return; // real player: no dot

        int key = (button << 1) | (secondPlayer ? 1 : 0);
        if (down) {
            if (!g_dots.count(key)) spawnDot(key);   // already held: keep same dot
        } else {
            removeDot(key);                          // dot lasts until release
        }
    }

    bool inPlayLayer(PlayerObject* p) {
        auto pl = PlayLayer::get();
        return pl && (pl->m_player1 == p || pl->m_player2 == p);
    }
}

// --- Detect REAL finger input (bots skip the touch path) -------------------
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

// --- Hook 1: button input at the game layer --------------------------------
class $modify(BCDGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        GJBaseGameLayer::handleButton(down, button, isPlayer1);

        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return; // ignore editor

        onButton("game", down, button, !isPlayer1);
    }
};

// --- Hook 2: button input at the player ------------------------------------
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

// --- Cleanup ----------------------------------------------------------------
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
