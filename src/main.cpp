#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#if __has_include(<Geode/ui/GeodeUI.hpp>)
    #include <Geode/ui/GeodeUI.hpp>
    #define HAS_GEODE_UI 1
#endif

// Cheat API ships its header under two different paths depending on version.
#if __has_include(<legowiifun.cheat_api/include/cheatAPI.hpp>)
    #include <legowiifun.cheat_api/include/cheatAPI.hpp>
    #define HAS_CHEAT_API 1
#elif __has_include(<legowiifun.cheatAPI/include/cheatAPI.hpp>)
    #include <legowiifun.cheatAPI/include/cheatAPI.hpp>
    #define HAS_CHEAT_API 1
#endif

#include "gdr2.hpp"
#include "formats.hpp"

#include <climits>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <vector>

using namespace geode::prelude;

constexpr int kWorldZ = 500;
constexpr int kLaneZ  = 1000;
constexpr double kDefaultTapMs = 45.0;
constexpr float kMaxStep = 0.1f;

constexpr float kSpeeds[5] = { 251.16f, 311.58f, 387.42f, 468.00f, 576.00f };
constexpr int   kSpeedIDs[5] = { 200, 201, 202, 203, 1334 };

constexpr double kFlashTime = 0.28;
constexpr float kBodyWidth = 0.44f;

static uint64_t tapFrames(double fps) {
    const double ms = double(Mod::get()->getSettingValue<int64_t>("tap-ms"));
    return uint64_t(std::max(1.0, fps * ms / 1000.0));
}

enum : uint8_t { kPending = 0, kActive = 1, kDone = 2 };

static std::filesystem::path macroDir() {
    auto p = Mod::get()->getConfigDir() / "macros";
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

static std::vector<uint8_t> readFile(std::filesystem::path const& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return {};
    return { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
}

static std::string levelKey(GJGameLevel* level) {
    if (!level) return "macro-none";
    const int id = level->m_levelID.value();
    if (id > 0) return "macro-" + std::to_string(id);
    std::string s = "macro-local-" + std::string(level->m_levelName);
    for (auto& c : s) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') c = '_';
    }
    return s;
}

static std::string pickedMacro(GJGameLevel* level) {
    return Mod::get()->getSavedValue<std::string>(levelKey(level), "");
}

static void setPickedMacro(GJGameLevel* level, std::string const& file) {
    Mod::get()->setSavedValue<std::string>(levelKey(level), file);
}

struct MacroEntry {
    std::string file;
    size_t presses = 0;
    double fps = 240.0;
    double seconds = 0.0;
    uint32_t levelID = 0;
    std::string levelName;
    size_t inputs = 0;
};

static std::vector<MacroEntry> listMacros() {
    std::vector<MacroEntry> out;
    std::error_code ec;
    for (auto const& e : std::filesystem::directory_iterator(macroDir(), ec)) {
        if (!e.is_regular_file(ec)) continue;
        if (!fmts::knownExtension(e.path().extension().string())) continue;
        auto rep = fmts::parseAny(readFile(e.path()));
        if (!rep) continue;
        MacroEntry m;
        m.file = e.path().filename().string();
        m.presses = rep->holds().size();
        m.inputs = rep->inputs.size();
        m.fps = rep->framerate > 0.0 ? rep->framerate : 240.0;
        m.seconds = rep->seconds();
        m.levelID = rep->levelID;
        m.levelName = rep->levelName;
        out.push_back(std::move(m));
    }
    std::sort(out.begin(), out.end(),
              [](MacroEntry const& a, MacroEntry const& b) { return a.file < b.file; });
    return out;
}

static std::string squash(std::string const& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
    }
    return out;
}

static bool filenameHasID(std::string const& stem, int id) {
    if (id <= 0) return false;
    const std::string want = std::to_string(id);
    for (size_t i = 0; (i = stem.find(want, i)) != std::string::npos; ++i) {
        const bool leftOk  = i == 0 || !std::isdigit(static_cast<unsigned char>(stem[i - 1]));
        const size_t after = i + want.size();
        const bool rightOk = after >= stem.size()
                          || !std::isdigit(static_cast<unsigned char>(stem[after]));
        if (leftOk && rightOk) return true;
    }
    return false;
}

static std::optional<gdr2::Replay> findMacro(GJGameLevel* level) {
    if (!level) return std::nullopt;

    const auto forced = pickedMacro(level);
    if (!forced.empty()) {
        const auto p = macroDir() / forced;
        std::error_code fec;
        if (std::filesystem::exists(p, fec)) {
            auto rep = fmts::parseAny(readFile(p));
            if (rep) {
                log::info("macro (picked): {} | {} inputs | {} tps | {:.2f}s",
                          forced, rep->inputs.size(), rep->framerate, rep->seconds());
                return rep;
            }
            log::warn("picked macro {} will not parse, falling back", forced);
        } else {
            log::warn("picked macro {} is gone, falling back", forced);
        }
    }

    const int wantID = level->m_levelID.value();
    const std::string wantName = level->m_levelName;
    log::info("level {} \"{}\" | scanning {}", wantID, wantName, macroDir().string());

    enum { kNone = 0, kFileName, kFileID, kRepName, kRepID };

    const std::string wantSquash = squash(wantName);

    std::string bestFile;
    std::optional<gdr2::Replay> best;
    int bestRank = kNone;
    std::vector<std::string> seen;

    std::error_code ec;
    for (auto const& e : std::filesystem::directory_iterator(macroDir(), ec)) {
        if (!e.is_regular_file(ec)) continue;
        if (!fmts::knownExtension(e.path().extension().string())) continue;
        const auto fname = e.path().filename().string();
        const auto stem  = e.path().stem().string();

        auto rep = fmts::parseAny(readFile(e.path()));
        if (!rep) {
            log::warn("  {} failed to parse", fname);
            continue;
        }
        seen.push_back(fname);

        int rank = kNone;
        if (wantID > 0 && int(rep->levelID) == wantID)                      rank = kRepID;
        else if (!rep->levelName.empty() && squash(rep->levelName) == wantSquash)
                                                                            rank = kRepName;
        else if (wantID > 0 && stem == std::to_string(wantID))            rank = kFileID;
        else if (filenameHasID(stem, wantID))                               rank = kFileID;
        else if (!wantSquash.empty() && squash(stem) == wantSquash)         rank = kFileName;

        if (rank <= bestRank) continue;
        bestRank = rank;
        bestFile = fname;
        best = std::move(rep);
    }

    if (best) {
        static char const* why[] = {
            "",
            "filename matches the level name",
            "filename carries the level id",
            "macro stores this level name",
            "macro stores this level id"
        };
        log::info("macro: {} | {} inputs | {} tps | {:.2f}s | bot {} | {}",
                  bestFile, best->inputs.size(), best->framerate,
                  best->seconds(), best->botName, why[bestRank]);
        return best;
    }

    if (seen.empty()) {
        log::info("no macros in {}", macroDir().string());
    } else {
        log::info("no macro matched this level. {} readable file(s) present. "
                  "Rename one to \"{}\" plus its extension, or pick it from the "
                  "pause menu:",
                  seen.size(), wantID > 0 ? std::to_string(wantID) : wantName);
        for (auto const& s : seen) log::info("    {}", s);
    }
    return std::nullopt;
}

static ccColor4F tint(char const* colourKey, char const* transKey) {
    const auto c = Mod::get()->getSettingValue<ccColor3B>(colourKey);
    const auto t = Mod::get()->getSettingValue<int64_t>(transKey);
    const float a = 1.f - float(std::clamp<int64_t>(t, 0, 100)) / 100.f;
    return { c.r / 255.f, c.g / 255.f, c.b / 255.f, a };
}

struct Look {
    ccColor4F indicator, p2, player, lane, laneP2;
    float width, ahead;
    double offset;
    bool  showPlayer, showLane, laneLeft, showAccuracy, splitLane, edgeMarker;
    bool  holdTracks, pressBadge, playerSquare, circleNotes, flipLane, laneMiddle;
    float badgeSize, laneWindow, laneScale, laneDepth, midHit;
    double perfectSec, okSec;
    int   maxNotes;
};

static Look readSettings() {
    Look l;
    l.indicator    = tint("color", "transparency");
    l.p2           = tint("p2-color", "p2-transparency");
    l.player       = tint("player-color", "player-transparency");
    l.lane         = tint("color", "lane-transparency");
    l.laneP2       = tint("p2-color", "lane-transparency");
    l.width        = float(Mod::get()->getSettingValue<double>("line-width"));
    l.ahead        = float(Mod::get()->getSettingValue<double>("look-ahead"));
    l.offset       = double(Mod::get()->getSettingValue<int64_t>("timing-offset")) / 1000.0;
    l.showPlayer   = Mod::get()->getSettingValue<bool>("player-line");
    l.showLane     = Mod::get()->getSettingValue<bool>("lane");
    l.laneLeft     = Mod::get()->getSettingValue<std::string>("lane-side") != "Right";
    l.laneWindow   = std::max(0.05f, float(Mod::get()->getSettingValue<double>("lane-window")));
    l.laneScale    = float(Mod::get()->getSettingValue<double>("lane-scale"));
    l.laneDepth    = float(Mod::get()->getSettingValue<double>("lane-depth"));
    l.midHit       = std::clamp(float(Mod::get()->getSettingValue<double>("mid-lane-hit")), 0.08f, 0.5f);
    l.circleNotes  = Mod::get()->getSettingValue<std::string>("note-shape") == "Circle";
    l.flipLane     = Mod::get()->getSettingValue<bool>("lane-flip");
    l.laneMiddle   = Mod::get()->getSettingValue<std::string>("lane-side") == "Middle";
    l.splitLane    = Mod::get()->getSettingValue<bool>("p2-lane");
    l.edgeMarker   = Mod::get()->getSettingValue<bool>("edge-marker");
    l.holdTracks   = Mod::get()->getSettingValue<bool>("hold-tracks");
    l.pressBadge   = Mod::get()->getSettingValue<bool>("press-badge");
    l.playerSquare = Mod::get()->getSettingValue<bool>("player-square");
    l.badgeSize    = float(Mod::get()->getSettingValue<double>("badge-size"));
    l.showAccuracy = Mod::get()->getSettingValue<bool>("accuracy");
    l.perfectSec   = double(Mod::get()->getSettingValue<int64_t>("perfect-ms")) / 1000.0;
    l.okSec        = double(Mod::get()->getSettingValue<int64_t>("ok-ms")) / 1000.0;
    l.maxNotes     = std::max(1, int(Mod::get()->getSettingValue<int64_t>("max-notes")));
    return l;
}

static CCDrawNode* makeNode() {
    auto n = CCDrawNode::create();
    n->setBlendFunc({ GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA });
    n->setCascadeOpacityEnabled(false);
    n->setCascadeColorEnabled(false);
    return n;
}

static void poly(CCDrawNode* n, CCPoint a, CCPoint b, CCPoint c, CCPoint d, ccColor4F col) {
    if (!n || col.a <= 0.002f) return;
    CCPoint v[4] = { a, b, c, d };
    n->drawPolygon(v, 4, col, 0.f, { 0.f, 0.f, 0.f, 0.f });
}

static void quad(CCDrawNode* n, float x0, float x1, float y0, float y1, ccColor4F c) {
    if (!n || x1 <= x0 || y1 <= y0) return;
    poly(n, { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 }, c);
}

static void stroke(CCDrawNode* n, CCPoint a, CCPoint b, float t, ccColor4F c) {
    if (!n) return;
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.001f) return;
    const float nx = -dy / len * t, ny = dx / len * t;
    poly(n, { a.x + nx, a.y + ny }, { a.x - nx, a.y - ny },
            { b.x - nx, b.y - ny }, { b.x + nx, b.y + ny }, c);
}

static void stadium(CCDrawNode* n, float cx, float yBot, float yTop, float w, ccColor4F c) {
    if (!n || c.a <= 0.002f || w <= 0.f) return;
    constexpr int SEG = 14;
    const float r = w * 0.5f;
    constexpr float PI = 3.14159265f;
    if (yTop < yBot) std::swap(yTop, yBot);

    CCPoint v[2 * (SEG + 1)];
    int k = 0;
    for (int i = 0; i <= SEG; ++i) {
        const float a = PI + PI * float(i) / float(SEG);
        v[k++] = CCPoint(cx + r * std::cos(a), yBot + r * std::sin(a));
    }
    for (int i = 0; i <= SEG; ++i) {
        const float a = PI * float(i) / float(SEG);
        v[k++] = CCPoint(cx + r * std::cos(a), yTop + r * std::sin(a));
    }
    n->drawPolygon(v, static_cast<unsigned int>(k), c, 0.f, { 0.f, 0.f, 0.f, 0.f });
}

static void square(CCDrawNode* n, float cx, float cy, float half, float t, ccColor4F c) {
    quad(n, cx - half, cx + half, cy + half - t, cy + half, c);
    quad(n, cx - half, cx + half, cy - half, cy - half + t, c);
    quad(n, cx - half, cx - half + t, cy - half, cy + half, c);
    quad(n, cx + half - t, cx + half, cy - half, cy + half, c);
}

static ccColor4F verdictColour(double off, double perfect, double ok) {
    if (off <= perfect) return { 0.28f, 1.00f, 0.42f, 1.f };
    if (off <= ok) {
        const float t = (ok > perfect)
                      ? float((off - perfect) / (ok - perfect)) : 0.f;
        return { 1.00f, 0.90f - 0.42f * t, 0.18f - 0.12f * t, 1.f };
    }
    return { 1.00f, 0.26f, 0.30f, 1.f };
}

static ccColor3B toC3B(ccColor4F c) {
    return {
        GLubyte(std::clamp(c.r, 0.f, 1.f) * 255.f),
        GLubyte(std::clamp(c.g, 0.f, 1.f) * 255.f),
        GLubyte(std::clamp(c.b, 0.f, 1.f) * 255.f)
    };
}

static ccColor4F lighten(ccColor4F c, float k) {
    return {
        std::clamp(c.r * k, 0.f, 1.f),
        std::clamp(c.g * k, 0.f, 1.f),
        std::clamp(c.b * k, 0.f, 1.f),
        c.a
    };
}

constexpr float  kBucket     = 120.f;
constexpr size_t kMaxBuckets = 4096;

static std::string packProf(std::vector<uint16_t> const& p) {
    std::string s;
    s.reserve(p.size() * 4);
    for (size_t i = 0; i < p.size(); ++i) {
        if (i) s += ',';
        s += std::to_string(p[i]);
    }
    return s;
}

static std::vector<uint16_t> unpackProf(std::string const& s) {
    std::vector<uint16_t> p;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        long v = 0;
        try { v = std::stol(s.substr(i, j - i)); }
        catch (...) { return {}; }
        if (v < 0 || v > 2000) return {};
        p.push_back(static_cast<uint16_t>(v));
        if (p.size() > kMaxBuckets) return {};
        i = j + 1;
    }
    return p;
}

constexpr double kTpsTable[] = {
    60.0, 75.0, 120.0, 144.0, 180.0, 240.0, 360.0, 480.0,
    600.0, 720.0, 960.0, 1200.0, 2400.0
};

static float snapSpeed(float v) {
    float best = kSpeeds[1], bestErr = 1e9f;
    for (float s : kSpeeds) {
        const float e = std::abs(s - v);
        if (e < bestErr) { bestErr = e; best = s; }
    }
    return best;
}

static Look readSettingsCached() {
    using Clock = std::chrono::steady_clock;
    static Look cached = readSettings();
    static auto nextAt = Clock::now();
    const auto now = Clock::now();
    if (now >= nextAt) {
        nextAt = now + std::chrono::milliseconds(200);
        cached = readSettings();
    }
    return cached;
}

static const char* kDisc = "bogdoner.click-indicators/taikohitcircle.png";

class $modify(IndicatorLayer, PlayLayer) {
    struct Portal { float x; float v; };
    struct Seg    { double t; float x; float v; };

    struct Fields {
        std::vector<gdr2::Hold> holds;
        std::vector<uint8_t>    state;
        std::vector<uint8_t>    judged;
        std::vector<Portal>     portals;
        std::vector<Seg>        segs;
        float levelEndX = 0.f;
        bool  portalsScanned = false;
        int   scanTries = 0;
        double macroSeconds = 0.0;

        CCDrawNode*    world = nullptr;
        bool           worldDetached = false;
        CCDrawNode*    lane = nullptr;
        CCLabelBMFont* verdict = nullptr;
        CCLabelBMFont* tally = nullptr;

        double fps = 240.0;
        bool   active = false;
        bool   hasP2 = false;
        bool   everDual = false;
        bool   p2Warned = false;

        double levelTime = 0.0;
        float  startX = 0.f;
        float  speed = kSpeeds[1];
        float  lastX = 0.f;
        double lastSpeedTime = 0.0;
        float  spawnX = -1e9f;
        float  measX0 = -1.f;
        double measT0 = 0.0;

        double scale = 1.0;

        double clockBase = 0.0;
        double timeBase = 0.0;
        bool   anchored = false;
        double clockAccum = 0.0;
        bool   gameTimer = true;
        double timerStall = 0.0;
        double lastDriftLog = 0.0;
        bool   platformer = false;

        std::vector<uint16_t> prof;
        bool   profDirty = false;
        std::string profKey;
        float  lastProfX = -1e9f;
        double lastProfT = 0.0;
        float  startSpeed = kSpeeds[1];
        bool   startSpeedKnown = false;
        std::string speedKey;
        double nextCheckAt = 0.0;
        bool   posClock = false;
        double fallbackNow = 0.0;

        size_t cursor = 0;
        size_t missCursor = 0;

        int nPerfect = 0, nOk = 0, nMiss = 0;
        double verdictAt = -10.0;
        double flashAt = -10.0;
        ccColor4F flashCol = { 1.f, 1.f, 1.f, 1.f };

        static constexpr int kQueue = 32;
        double pressTimes[kQueue] = {};
        uint8_t pressIsP2[kQueue] = {};
        std::atomic<int> pressWrite{ 0 };
        int pressRead = 0;

        std::atomic<int> holdMask{ 0 };
        bool cheatFlagged = false;
        bool noteAtLine = false;

        int      offsetFrames = 0;
        float    spikeX = -1.f;
        double   spikeTime = -1.0;
        bool     spikeLogged = false;
        float    lbX0 = 0.f, lbX1 = 0.f, lbY0 = 0.f, lbY1 = 0.f;
        bool     lbSet = false;
        uint64_t firstPressFrame = 0;
        double   firstClickAt = -1.0;
        static constexpr size_t kClickLog = 64;
        std::vector<double> clickLog;
        std::string offsetKey;

        CCNode* laneRoot = nullptr;
        CCNode* spriteHost = nullptr;
        std::vector<CCSprite*> discs, rings, targets;
        size_t discUsed = 0, ringUsed = 0;
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        if (!Mod::get()->getSettingValue<bool>("enabled")) return true;

        auto f = m_fields.self();

        f->speedKey = "startspeed-" + (level && level->m_levelID.value() > 0
                        ? std::to_string(level->m_levelID.value())
                        : ("local-" + std::string(level ? level->m_levelName.c_str() : "")));
        f->offsetKey = "offset3-" + levelKey(level);
        f->offsetFrames = static_cast<int>(Mod::get()->getSavedValue<int64_t>(f->offsetKey, 0));

        if (this->m_levelSettings) {
            static const int kFromEnum[5] = { 1, 0, 2, 3, 4 };
            const int e = int(this->m_levelSettings->m_startSpeed);
            if (e >= 0 && e < 5) {
                f->startSpeed = kSpeeds[kFromEnum[e]];
                f->startSpeedKnown = true;
                log::info("start speed {:.0f} u/s from the level header", f->startSpeed);
            }
        }

        if (!f->startSpeedKnown) {
            const double cached = Mod::get()->getSavedValue<double>(f->speedKey, 0.0);
            if (cached > 100.0) {
                f->startSpeed = float(cached);
                f->startSpeedKnown = true;
                log::info("start speed {:.0f} u/s from cache", f->startSpeed);
            }
        }

        f->profKey = "vprof-" + levelKey(level);
        f->prof = unpackProf(Mod::get()->getSavedValue<std::string>(f->profKey, ""));
        if (!f->prof.empty()) {
            size_t known = 0;
            for (auto v : f->prof) if (v) ++known;
            log::info("measured speed profile: {} of {} slices known, out to x {:.0f}",
                      known, f->prof.size(), double(f->prof.size()) * kBucket);
        }

        f->world = makeNode();
        if (m_objectLayer && m_objectLayer->getParent()) {
            m_objectLayer->getParent()->addChild(f->world, m_objectLayer->getZOrder() + 1);
            f->worldDetached = true;
        } else if (m_objectLayer) {
            m_objectLayer->addChild(f->world, kWorldZ);
        } else {
            this->addChild(f->world, kWorldZ);
        }

        f->laneRoot = CCNode::create();
        this->addChild(f->laneRoot, kLaneZ);

        f->lane = makeNode();
        f->laneRoot->addChild(f->lane, 0);

        f->spriteHost = CCNode::create();
        f->laneRoot->addChild(f->spriteHost, 1);

        f->verdict = CCLabelBMFont::create("", "chatFont.fnt");
        if (f->verdict) {
            f->verdict->setScale(0.42f);
            f->verdict->setAnchorPoint({ 0.5f, 0.5f });
            this->addChild(f->verdict, kLaneZ + 1);
        }

        f->tally = CCLabelBMFont::create("", "chatFont.fnt");
        if (f->tally) {
            f->tally->setScale(0.34f);
            f->tally->setAnchorPoint({ 0.5f, 0.5f });
            f->tally->setOpacity(150);
            this->addChild(f->tally, kLaneZ + 1);
        }

        auto rep = findMacro(level);
        if (!rep) {
            log::info("no macro for this level, nodes ready for a manual pick");
            return true;
        }
        intake(*rep);
        f->active = !f->holds.empty();
        tryScanPortals();
        return true;
    }

    void tryScanPortals() {
        auto f = m_fields.self();
        if (f->portalsScanned) return;
        if (++f->scanTries > 300) {
            f->portalsScanned = true;
            log::warn("gave up looking for level objects, assuming a flat 1x level");
            return;
        }
        if (!m_objects || m_objects->count() == 0) return;

        scanPortals();
        f->portalsScanned = true;

        const double walk = timeToReach(f->levelEndX);
        if (f->platformer) {
            f->posClock = false;
            log::info("platformer level, running on physics steps only");
        } else if (walk > 1.0) {
            f->posClock = true;
        } else {
            log::warn("walk came out at {:.2f}s, keeping the accumulated clock", walk);
        }

        const bool bad = walk > 1.0 && f->macroSeconds > walk * 1.02;
        log::info("scanned {} objects on try {}: {} speed portals, level ends at x {:.0f}",
                  m_objects->count(), f->scanTries, f->portals.size(), f->levelEndX);
        log::info("portal walk check: whole level {:.2f}s vs macro {:.2f}s  ratio {:.3f}  "
                  "start speed {:.0f}{}",
                  walk, f->macroSeconds,
                  f->macroSeconds > 0.01 ? walk / f->macroSeconds : 0.0,
                  levelStartSpeed(),
                  bad ? "  <-- macro longer than the level, wrong macro?" : "  ok");

        checkDeclaredFps(walk);
    }

    void checkDeclaredFps(double walk) {
        auto f = m_fields.self();
        if (f->platformer || walk < 1.0 || f->holds.empty()) return;
        if (f->fps <= 260.0) return;
        if (f->macroSeconds > walk * 0.75) return;

        double best = 0.0, bestErr = 1e9;
        for (double cand : kTpsTable) {
            if (cand >= f->fps - 1.0) continue;
            const double corrected = f->macroSeconds * (f->fps / cand);
            const double err = std::abs(corrected - walk) / walk;
            if (err < bestErr) { bestErr = err; best = cand; }
        }
        if (best <= 0.0 || bestErr > 0.12) {
            log::warn("macro says {:.0f} tps and reads as {:.2f}s, but this level "
                      "walks in {:.2f}s. Cannot tell what rate it was really "
                      "counted at, leaving it alone.", f->fps, f->macroSeconds, walk);
            return;
        }

        const double was = f->fps;
        f->fps = best;
        f->macroSeconds = f->macroSeconds * (was / best);
        log::warn("macro claims {:.0f} tps but its frames are counted at {:.0f}: "
                  "at {:.0f} it would be {:.2f}s on a {:.2f}s level, at {:.0f} it "
                  "is {:.2f}s ({:.1f}% off). Using {:.0f}.",
                  was, best, was, f->macroSeconds * best / was, walk,
                  best, f->macroSeconds, bestErr * 100.0, best);
    }

    void scanPortals() {
        auto f = m_fields.self();
        f->portals.clear();
        f->levelEndX = 0.f;
        if (!m_objects) return;

        for (unsigned i = 0; i < m_objects->count(); ++i) {
            auto obj = static_cast<GameObject*>(m_objects->objectAtIndex(i));
            if (!obj) continue;
            for (int k = 0; k < 5; ++k) {
                if (obj->m_objectID == kSpeedIDs[k]) {
                    f->portals.push_back({ obj->getPositionX(), kSpeeds[k] });
                    break;
                }
            }
            if (obj->getPositionX() > f->levelEndX) f->levelEndX = obj->getPositionX();
        }
        std::sort(f->portals.begin(), f->portals.end(),
                  [](Portal const& a, Portal const& b) { return a.x < b.x; });

        f->segs.clear();
        float x = 0.f, v = levelStartSpeed();
        double t = 0.0;
        f->segs.push_back({ 0.0, 0.f, v });
        for (auto const& p : f->portals) {
            if (p.x <= x) {
                f->segs.back().v = p.v;
                v = p.v;
                continue;
            }
            t += double(p.x - x) / double(v);
            x = p.x;
            v = p.v;
            f->segs.push_back({ t, x, v });
        }
    }

    double tAtX(float px) {
        auto const& S = m_fields->segs;
        if (S.empty()) return 0.0;
        size_t lo = 0, hi = S.size() - 1;
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (S[mid].x <= px) lo = mid; else hi = mid - 1;
        }
        return S[lo].t + double(px - S[lo].x) / double(S[lo].v);
    }

    void setCheating(bool on) {
        auto f = m_fields.self();
        if (on == f->cheatFlagged) return;
        if (!Mod::get()->getSettingValue<bool>("cheat-indicator")) return;
        f->cheatFlagged = on;
#ifdef HAS_CHEAT_API
        if (on) (void)cheatAPIEvents::setCheatingAll();
        else    (void)cheatAPIEvents::endCheatingAll();
        log::debug("cheat api told: {}", on);
#endif
    }

    void onQuit() {
        setCheating(false);
        saveProf();
        PlayLayer::onQuit();
    }

    void reloadMacro() {
        auto f = m_fields.self();
        auto rep = findMacro(m_level);
        f->holds.clear();
        f->hasP2 = false;
        f->active = false;
        if (rep) {
            intake(*rep);
            if (f->portalsScanned) checkDeclaredFps(timeToReach(f->levelEndX));
            f->active = !f->holds.empty();
        } else {
            f->state.clear();
            f->judged.clear();
            f->cursor = f->missCursor = 0;
        }
        f->nPerfect = f->nOk = f->nMiss = 0;
        if (f->world) f->world->clear();
        if (f->lane)  f->lane->clear();
        if (f->spriteHost) hideSprites();
        log::info("macro reloaded: {} presses", f->holds.size());
    }

    int alignByPattern() {
        auto f = m_fields.self();
        if (f->holds.empty() || f->clickLog.size() < 3) return INT_MIN;

        std::vector<double> mt;
        mt.reserve(f->holds.size());
        for (auto const& h : f->holds) {
            if (!h.player2) mt.push_back(double(h.start) / f->fps);
        }
        if (mt.size() < 2) return INT_MIN;
        std::sort(mt.begin(), mt.end());

        constexpr double cap = 0.25;
        auto costOf = [&](double sh) {
            double score = 0.0;
            for (double c : f->clickLog) {
                const double t = c + sh;
                auto it = std::lower_bound(mt.begin(), mt.end(), t);
                double d = cap;
                if (it != mt.end())   d = std::min(d, *it - t);
                if (it != mt.begin()) d = std::min(d, t - *(it - 1));
                score += d;
            }
            return score;
        };

        double bestShift = 0.0, bestScore = 1e18;
        for (int i = -6000; i <= 6000; ++i) {
            const double sh = double(i) * 0.001;
            const double score = costOf(sh);
            if (score < bestScore) { bestScore = score; bestShift = sh; }
        }

        const double perClick = bestScore / double(f->clickLog.size());
        if (perClick > 0.06) {
            log::warn("pattern align: best fit is {:.0f}ms off per click, too loose to trust.",
                      perClick * 1000.0);
            return INT_MIN;
        }

        f->offsetFrames += int(std::llround(-bestShift * f->fps));
        Mod::get()->setSavedValue<int64_t>(f->offsetKey, int64_t(f->offsetFrames));
        reloadMacro();
        return f->offsetFrames;
    }

    bool canPatternAlign() {
        return m_fields->clickLog.size() >= 3 && !m_fields->holds.empty();
    }

    int alignToFirstClick() {
        auto f = m_fields.self();
        if (f->holds.empty() || f->firstClickAt < 0.0) return INT_MIN;

        const double macroAt  = double(f->firstPressFrame) / f->fps;
        const double deltaSec = f->firstClickAt - macroAt;
        if (std::abs(deltaSec) > 30.0) return INT_MIN;

        f->offsetFrames += int(std::llround(deltaSec * f->fps));
        Mod::get()->setSavedValue<int64_t>(f->offsetKey, int64_t(f->offsetFrames));
        reloadMacro();
        return f->offsetFrames;
    }

    void setOffset(int frames) {
        auto f = m_fields.self();
        f->offsetFrames = frames;
        Mod::get()->setSavedValue<int64_t>(f->offsetKey, int64_t(frames));
        reloadMacro();
    }

    int currentOffset() { return m_fields.self()->offsetFrames; }
    bool canAlign() {
        auto f = m_fields.self();
        return !f->holds.empty() && f->firstClickAt >= 0.0;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        auto f = m_fields.self();
        if (!f->active) return;

        saveProf();
        f->lastProfX = -1e9f;
        f->lastProfT = 0.0;
        f->levelTime = 0.0;
        f->firstClickAt = -1.0;
        f->clickLog.clear();
        f->spikeTime = -1.0;
        f->spikeX = -1.f;
        f->everDual = false;
        f->p2Warned = false;
        f->startX = m_player1 ? m_player1->getPositionX() : 0.f;
        f->lastX = f->startX;
        f->speed = kSpeeds[1];
        f->lastSpeedTime = 0.0;
        f->spawnX = -1e9f;
        f->measX0 = -1.f;
        f->measT0 = 0.0;
        f->cursor = 0;
        f->missCursor = 0;
        f->fallbackNow = 0.0;
        f->clockBase = 0.0;
        f->clockAccum = 0.0;
        f->timeBase = 0.0;
        f->gameTimer = true;
        f->timerStall = 0.0;
        f->lastDriftLog = 0.0;
        f->anchored = false;
        f->nPerfect = f->nOk = f->nMiss = 0;
        f->verdictAt = -10.0;
        f->flashAt = -10.0;
        f->state.assign(f->holds.size(), kPending);
        f->judged.assign(f->holds.size(), 0);
        f->pressRead = 0;
        f->pressWrite.store(0, std::memory_order_release);
        f->holdMask.store(0, std::memory_order_release);
        if (f->verdict) f->verdict->setString("");
        if (f->tally) f->tally->setString("");
    }

    double absTime() {
        auto f = m_fields.self();
        if (!f->anchored) return f->fallbackNow;
        if (f->gameTimer) return f->clockBase + (this->m_timePlayed - f->timeBase);
        return f->clockBase + f->clockAccum;
    }

    double posTime() {
        return tAtX(m_player1 ? m_player1->getPositionX() : 0.f);
    }

    double profTime(float px, double* coverage = nullptr) {
        auto f = m_fields.self();
        if (coverage) *coverage = 0.0;
        if (px <= 0.f) return 0.0;

        double t = 0.0;
        size_t measured = 0, total = 0;
        for (float x = 0.f; x < px; x += kBucket) {
            const float w = std::min(kBucket, px - x);
            const size_t b = size_t(x / kBucket);
            ++total;

            float v = 0.f;
            if (b < f->prof.size() && f->prof[b] > 0) {
                v = float(f->prof[b]);
                ++measured;
            } else {
                v = speedAt(x + w * 0.5f);
            }
            if (v < 1.f) v = kSpeeds[1];

            t += double(w) / double(v);
        }
        if (coverage && total) *coverage = double(measured) / double(total);
        return t;
    }

    void measureProfile(float px, bool alive) {
        auto f = m_fields.self();
        if (!alive || f->platformer) return;

        if (f->lastProfX < -1e8f) {
            f->lastProfX = px;
            f->lastProfT = this->m_timePlayed;
            return;
        }

        const double span = this->m_timePlayed - f->lastProfT;
        if (span < 0.05) return;

        const float from = f->lastProfX;
        const float dx = px - from;
        f->lastProfX = px;
        f->lastProfT = this->m_timePlayed;

        if (dx <= 0.f) return;
        const float v = float(dx / span);
        if (v < 1.f || v > 2000.f) return;

        size_t b0 = size_t(std::max(0.f, from) / kBucket);
        size_t b1 = size_t(std::max(0.f, px) / kBucket);
        if (b0 >= kMaxBuckets) return;
        if (b1 >= kMaxBuckets) b1 = kMaxBuckets - 1;
        if (f->prof.size() <= b1) f->prof.resize(b1 + 1, 0);

        const uint16_t nv = uint16_t(std::lround(v));
        for (size_t b = b0; b <= b1; ++b) {
            if (f->prof[b] == 0 || std::abs(int(f->prof[b]) - int(nv)) > 3) {
                f->prof[b] = nv;
                f->profDirty = true;
            }
        }
    }

    void saveProf() {
        auto f = m_fields.self();
        if (!f->profDirty || f->profKey.empty() || f->prof.empty()) return;
        f->profDirty = false;
        Mod::get()->setSavedValue<std::string>(f->profKey, packProf(f->prof));
    }

    float levelStartSpeed() {
        auto f = m_fields.self();
        for (auto const& p : f->portals) {
            if (p.x <= 20.f) return p.v;
            break;
        }
        return f->startSpeed;
    }

    void learnStartSpeed(float px) {
        auto f = m_fields.self();
        if (f->platformer || f->startSpeedKnown || !f->portalsScanned) return;

        const float firstPortalX = f->portals.empty() ? 1e9f : f->portals[0].x;
        if (px >= firstPortalX) return;

        const double t = f->gameTimer ? this->m_timePlayed : f->levelTime;
        if (f->spawnX < -1e8f) f->spawnX = px;

        if (f->measX0 < 0.f) {
            if (px - f->spawnX < 10.f) return;
            f->measX0 = px;
            f->measT0 = t;
            return;
        }

        const double span = t - f->measT0;
        if (span < 0.25) return;

        const float v = float((px - f->measX0) / span);
        if (v < 1.f || v > 2000.f) return;

        const float s = snapSpeed(v);
        f->startSpeed = s;
        f->startSpeedKnown = true;
        Mod::get()->setSavedValue<double>(f->speedKey, double(s));
    }

    double timeToReach(float targetX) { return tAtX(targetX); }

    void findSpike() {
        auto f = m_fields.self();
        if (f->spikeX >= 0.f) return;
        auto spike = this->m_anticheatSpike;
        if (!spike) return;

        f->spikeX = spike->getPositionX();
        f->spikeTime = tAtX(f->spikeX);
        if (!f->spikeLogged) {
            f->spikeLogged = true;
            log::info("anticheat spike at x {:.1f}, reached at {:.3f}s",
                      f->spikeX, f->spikeTime);
        }
    }

    float speedAt(float px) {
        auto const& S = m_fields->segs;
        if (S.empty()) return m_fields->startSpeed;
        float v = S[0].v;
        for (auto const& s : S) {
            if (s.x <= px) v = s.v;
            else break;
        }
        return v;
    }

    float xRel(double t, double now, float px) {
        return px + (xAt(t) - xAt(now));
    }

    float xAt(double t) {
        auto f = m_fields.self();
        auto const& S = f->segs;
        if (S.empty()) return f->startX + float(t * f->speed);
        const double raw = t / (f->scale > 0.01 ? f->scale : 1.0);
        size_t lo = 0, hi = S.size() - 1;
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (S[mid].t <= raw) lo = mid; else hi = mid - 1;
        }
        return S[lo].x + float((raw - S[lo].t) * S[lo].v);
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        auto f = m_fields.self();
        if (!m_player1) return;
        if (!f->world || !f->lane || !f->spriteHost) return;

        if (!Mod::get()->getSettingValue<bool>("enabled") || !f->active) {
            f->world->clear();
            f->lane->clear();
            hideSprites();
            if (f->verdict) f->verdict->setVisible(false);
            if (f->tally)   f->tally->setVisible(false);
            setCheating(false);
            return;
        }
        setCheating(true);

        if (this->m_gameState.m_isDualMode && !f->everDual) {
            f->everDual = true;
            log::info("level went dual, player 2 notes are now live");
        }

        const bool alive = !m_player1->m_isDead;
        if (alive) {
            f->levelTime += std::min(dt, kMaxStep);
            f->fallbackNow = f->gameTimer ? this->m_timePlayed
                                          : f->fallbackNow + std::min(dt, kMaxStep);
        }

        const float px = m_player1->getPositionX();

        if (alive) {
            const double span = f->levelTime - f->lastSpeedTime;
            if (span >= 0.05) {
                const float v = float((px - f->lastX) / span);
                if (v > 1.f && v < 2000.f) f->speed = f->speed * 0.5f + v * 0.5f;
                f->lastX = px;
                f->lastSpeedTime = f->levelTime;
            }
        }

        tryScanPortals();
        learnStartSpeed(px);

        const bool fromStart = !this->m_startPosObject && !this->m_currentCheckpoint;

        if (alive && !f->anchored && (fromStart || f->portalsScanned || f->platformer)) {
            if (fromStart || f->platformer) {
                f->clockBase = 0.0;
            } else {
                double cov = 0.0;
                f->clockBase = profTime(px, &cov);
                log::info("resuming at x {:.0f} = {:.2f}s into the macro ({:.0f}% measured)",
                          px, f->clockBase, cov * 100.0);
            }

            f->timeBase = fromStart ? 0.0 : this->m_timePlayed;
            f->clockAccum = 0.0;
            f->anchored = true;
        }

        if (f->anchored && alive) {
            if (f->gameTimer) {
                const double elapsed = this->m_timePlayed - f->timeBase;
                if (elapsed <= f->clockAccum + 1e-9) {
                    f->timerStall += dt;
                    if (f->timerStall > 0.5) {
                        f->gameTimer = false;
                        log::warn("game timer is not advancing, falling back to accumulated time");
                    }
                } else {
                    f->timerStall = 0.0;
                    f->clockAccum = elapsed;
                }
            } else {
                f->clockAccum += std::min(dt, kMaxStep);
            }
        }

        measureProfile(px, alive);

        if (f->anchored && alive && f->posClock && !f->platformer
            && f->levelTime > f->lastDriftLog + 5.0) {
            f->lastDriftLog = f->levelTime;
            const double drift = posTime() - absTime();
            if (std::abs(drift) > 0.25)
                log::debug("position timeline is {:+.3f}s off the clock at x {:.0f}", drift, px);
        }

        if (f->worldDetached && m_objectLayer) {
            f->world->setPosition(m_objectLayer->getPosition());
            f->world->setScaleX(m_objectLayer->getScaleX());
            f->world->setScaleY(m_objectLayer->getScaleY());
            f->world->setRotation(m_objectLayer->getRotation());
            f->world->setSkewX(m_objectLayer->getSkewX());
            f->world->setSkewY(m_objectLayer->getSkewY());
        }

        const Look L = readSettingsCached();

        if (!f->anchored || !f->portalsScanned) {
            f->world->clear();
            f->lane->clear();
            hideSprites();
            return;
        }

        const double macroNow = absTime();
        const double now = macroNow - L.offset;

        const int w = f->pressWrite.load(std::memory_order_acquire);
        while (f->pressRead < w) {
            const int slot = f->pressRead % Fields::kQueue;
            judgePress(f->pressTimes[slot], f->pressIsP2[slot] != 0, L);
            ++f->pressRead;
        }

        if (f->posClock && alive && !f->platformer
            && f->levelTime > 3.0 && f->levelTime > f->nextCheckAt) {
            f->nextCheckAt = f->levelTime + 5.0;
            const float want = speedAt(px), got = f->speed;
            if (std::abs(want - got) > 25.f)
                log::debug("speed at x {:.0f}: timeline says {:.0f}, player is doing {:.0f}",
                           px, want, got);
        }

        if (f->laneRoot) {
            const auto winSz = CCDirector::get()->getWinSize();
            auto root = f->laneRoot;

            if (L.laneMiddle && f->lbSet) {
                const float band = f->lbX1 - f->lbX0;
                const float pad  = winSz.width * L.midHit;
                const float cy   = winSz.height - winSz.height * 0.025f - band;

                root->setScaleX(1.f);
                root->setScaleY(1.f);

                if (L.flipLane) {
                    root->setRotation(-90.f);
                    root->setPositionX(winSz.width - pad + f->lbY0);
                    root->setPositionY(cy - f->lbX0);
                } else {
                    root->setRotation(90.f);
                    root->setPositionX(pad - f->lbY0);
                    root->setPositionY(cy + f->lbX1);
                }
            } else {
                root->setRotation(0.f);
                root->setScaleX(1.f);
                root->setScaleY(L.flipLane ? -1.f : 1.f);
                root->setPositionX(0.f);
                root->setPositionY(L.flipLane ? winSz.height : 0.f);
            }
        }

        findSpike();

        retireActive(now);
        scoreMissed(now, L);

        if (f->platformer) f->world->clear();
        else               drawWorld(px, now, L);

        drawLane(now, L);
        updateLabels(L);
    }

    bool p2Live() {
        auto f = m_fields.self();
        return f->hasP2 && this->m_gameState.m_isDualMode;
    }

    bool skipP2(gdr2::Hold const& h) {
        if (!h.player2) return false;
        auto f = m_fields.self();
        if (this->m_gameState.m_isDualMode) return false;
        if (!f->p2Warned) {
            f->p2Warned = true;
            log::info("player 2 notes are hidden outside dual sections");
        }
        return true;
    }

    void retireActive(double now) {
        auto f = m_fields.self();
        const int held = f->holdMask.load(std::memory_order_acquire);
        for (size_t i = f->cursor; i < f->holds.size(); ++i) {
            auto const& h = f->holds[i];
            if (double(h.start) / f->fps > now + 1.0) break;
            if (f->state[i] != kActive) continue;
            const bool stillDown = (held & (h.player2 ? 2 : 1)) != 0;
            if (!stillDown || now > double(h.end) / f->fps)
                f->state[i] = kDone;
        }
    }

    CCSprite* take(std::vector<CCSprite*>& pool, size_t& used, const char* file) {
        auto f = m_fields.self();
        if (!f->spriteHost) return nullptr;
        if (used >= pool.size()) {
            auto s = CCSprite::create(file);
            if (!s) return nullptr;
            s->setAnchorPoint({ 0.5f, 0.5f });
            f->spriteHost->addChild(s);
            pool.push_back(s);
        }
        auto s = pool[used++];
        s->setVisible(true);
        return s;
    }

    void placeCircle(CCSprite* s, float x, float y, float diameter, ccColor4F c) {
        if (!s) return;
        const float w = s->getContentSize().width;
        s->setScale(w > 0.1f ? diameter / w : 1.f);
        s->setPosition({ x, y });
        s->setColor(toC3B(c));
        s->setOpacity(GLubyte(std::clamp(c.a, 0.f, 1.f) * 255.f));
    }

    void hideSprites() {
        auto f = m_fields.self();
        for (auto s : f->discs)   if (s) s->setVisible(false);
        for (auto s : f->rings)   if (s) s->setVisible(false);
        for (auto s : f->targets) if (s) s->setVisible(false);
        f->discUsed = f->ringUsed = 0;
    }

    void intake(gdr2::Replay const& rep) {
        auto f = m_fields.self();

        f->fps = rep.framerate > 0.0 ? rep.framerate : 240.0;
        f->platformer = rep.platformer;
        auto all = rep.holds();

        size_t dropped = 0;
        f->holds.clear();
        f->holds.reserve(all.size());
        for (auto h : all) {
            if (h.button != 1) {
                ++dropped;
                continue;
            }
            const int64_t s = int64_t(h.start) + f->offsetFrames;
            const int64_t e = int64_t(h.end)   + f->offsetFrames;
            if (e < 0) {
                ++dropped;
                continue;
            }
            h.start = uint64_t(std::max<int64_t>(s, 0));
            h.end   = uint64_t(std::max<int64_t>(e, 0));
            f->holds.push_back(h);
        }
        if (dropped) {
            log::info("dropped {} {} presses", dropped,
                      rep.platformer ? "left/right movement" : "non jump / out of range");
        }

        f->hasP2 = false;
        for (auto const& h : f->holds) {
            if (h.player2) {
                f->hasP2 = true;
                break;
            }
        }

        f->macroSeconds = std::max(0.0, double(int64_t(rep.lastFrame()) + f->offsetFrames)) / f->fps;
        f->state.assign(f->holds.size(), kPending);
        f->judged.assign(f->holds.size(), 0);
        f->cursor = 0;
        f->missCursor = 0;
        f->firstPressFrame = f->holds.empty() ? 0 : f->holds.front().start;
    }

    void onPlayerInput(bool down, bool isP2) {
        auto f = m_fields.self();
        if (!f->active) return;

        const int bit = isP2 ? 2 : 1;
        int cur = f->holdMask.load(std::memory_order_relaxed);
        f->holdMask.store(down ? (cur | bit) : (cur & ~bit), std::memory_order_release);
        if (!down) return;

        const int w = f->pressWrite.load(std::memory_order_relaxed);
        const int slot = w % Fields::kQueue;
        f->pressTimes[slot] = absTime();
        f->pressIsP2[slot]  = isP2 ? 1 : 0;
        f->pressWrite.store(w + 1, std::memory_order_release);
    }

    void judgePress(double pressTime, bool isP2, Look const& L) {
        auto f = m_fields.self();
        if (f->firstClickAt < 0.0 && !isP2) f->firstClickAt = pressTime - L.offset;
        if (!isP2 && f->clickLog.size() < Fields::kClickLog)
            f->clickLog.push_back(pressTime - L.offset);
        if (f->holds.empty()) return;
        if (f->state.size() != f->holds.size()) return;
        if (f->judged.size() != f->holds.size()) return;

        const double now = pressTime - L.offset;
        constexpr double missWindow = 0.30;
        const char* who = isP2 ? "P2 " : "";

        size_t best = SIZE_MAX;
        double bestDelta = 1e9;
        for (size_t i = f->cursor; i < f->holds.size(); ++i) {
            const double t0 = double(f->holds[i].start) / f->fps;
            if (t0 - now > missWindow) break;
            if (f->state[i] != kPending || f->holds[i].player2 != isP2) continue;
            if (skipP2(f->holds[i])) continue;
            const double d = now - t0;
            if (std::abs(d) < std::abs(bestDelta)) {
                bestDelta = d;
                best = i;
            }
        }

        if (best == SIZE_MAX || std::abs(bestDelta) > missWindow) {
            ++f->nMiss;
            const ccColor4F miss = verdictColour(1e9, L.perfectSec, L.okSec);
            flash(miss);
            if (L.showAccuracy) setVerdict(fmt::format("{}MISS", who), toC3B(miss));
            return;
        }

        const bool tap = f->holds[best].length() <= tapFrames(f->fps);
        f->state[best]  = tap ? kDone : kActive;
        f->judged[best] = 1;

        const double off = std::abs(bestDelta);
        const int ms = int(std::lround(off * 1000.0));
        const char* sign = bestDelta > 0 ? "+" : "-";

        const ccColor4F col = verdictColour(off, L.perfectSec, L.okSec);
        flash(col);
        if (off <= L.perfectSec) {
            ++f->nPerfect;
            if (L.showAccuracy) setVerdict(fmt::format("{}PERFECT", who), toC3B(col));
        } else if (off <= L.okSec) {
            ++f->nOk;
            if (L.showAccuracy) setVerdict(fmt::format("{}OK {}{}ms", who, sign, ms), toC3B(col));
        } else {
            ++f->nMiss;
            if (L.showAccuracy) setVerdict(fmt::format("{}MISS {}{}ms", who, sign, ms), toC3B(col));
        }
    }

    void scoreMissed(double now, Look const& L) {
        auto f = m_fields.self();
        if (f->judged.size() != f->holds.size()) return;
        constexpr double late = 0.30;
        while (f->missCursor < f->holds.size()) {
            const double t0 = double(f->holds[f->missCursor].start) / f->fps;
            if (t0 > now - late) break;
            if (!f->judged[f->missCursor]) {
                f->judged[f->missCursor] = 1;
                if (!skipP2(f->holds[f->missCursor])) {
                    ++f->nMiss;
                    const ccColor4F mc = verdictColour(1e9, L.perfectSec, L.okSec);
                    flash(mc);
                    if (L.showAccuracy) {
                        setVerdict(f->holds[f->missCursor].player2 ? "P2 MISS" : "MISS",
                                   toC3B(mc));
                    }
                }
            }
            ++f->missCursor;
        }
    }

    void flash(ccColor4F c) {
        auto f = m_fields.self();
        f->flashAt = f->levelTime;
        f->flashCol = c;
    }

    void setVerdict(std::string const& text, ccColor3B col) {
        auto f = m_fields.self();
        if (!f->verdict) return;
        f->verdict->setString(text.c_str());
        f->verdict->setColor(col);
        f->verdictAt = f->levelTime;
    }

    void updateLabels(Look const& L) {
        auto f = m_fields.self();
        if (!f->verdict || !f->tally) return;
        if (!L.showAccuracy) {
            f->verdict->setVisible(false);
            f->tally->setVisible(false);
            return;
        }
        f->verdict->setVisible(true);
        f->tally->setVisible(true);
        const double age = f->levelTime - f->verdictAt;
        const float a = age < 0.5 ? 1.f : std::max(0.f, 1.f - float((age - 0.5) / 0.6));
        f->verdict->setOpacity(GLubyte(a * 255.f));
        f->tally->setString(fmt::format("{} / {} / {}", f->nPerfect, f->nOk, f->nMiss).c_str());
    }

    void drawWorld(float px, double now, Look const& L) {
        auto f = m_fields.self();
        auto n = f->world;
        n->clear();

        if (!m_objectLayer) return;

        const auto win = CCDirector::get()->getWinSize();
        const CCPoint bl = m_objectLayer->convertToNodeSpace({ 0.f, 0.f });
        const CCPoint tr = m_objectLayer->convertToNodeSpace({ win.width, win.height });
        const float yLo = std::min(bl.y, tr.y) - 60.f;
        const float yHi = std::max(bl.y, tr.y) + 60.f;
        const float viewL = std::min(bl.x, tr.x);
        const float viewR = std::max(bl.x, tr.x);

        const float zoom  = m_objectLayer->getScale();
        const float half  = (L.badgeSize * 0.5f) / (zoom > 0.01f ? zoom : 1.f);
        const float thick = std::max(half * 0.34f, 0.6f);
        const float p1Y = m_player1 ? m_player1->getPositionY() : (bl.y + tr.y) * .5f;
        const float p2Y = m_player2 ? m_player2->getPositionY() : p1Y;

        const int held = f->holdMask.load(std::memory_order_acquire);

        while (f->posClock
               && f->cursor < f->holds.size()
               && f->judged[f->cursor]
               && f->state[f->cursor] == kDone
               && xRel(double(f->holds[f->cursor].end) / f->fps, now, px) < viewL - 200.f) {
            ++f->cursor;
        }

        int drawnCount = 0;
        for (size_t i = f->cursor; i < f->holds.size(); ++i) {
            auto const& h = f->holds[i];
            if (f->state[i] == kDone) continue;
            if (skipP2(h)) continue;
            if (drawnCount >= L.maxNotes) break;

            const double t0 = double(h.start) / f->fps;
            const double t1 = double(h.end) / f->fps;
            if (t0 - now > L.ahead) break;

            const float x0 = xRel(t0, now, px);
            const float x1 = xRel(t1, now, px);
            if (std::max(x1, x0) < viewL) continue;

            const ccColor4F c = h.player2 ? L.p2 : L.indicator;
            const bool tap = h.length() <= tapFrames(f->fps);
            const bool riding = L.holdTracks && !tap
                             && f->state[i] == kActive
                             && (held & (h.player2 ? 2 : 1)) != 0;

            float left, right;
            if (tap) {
                left  = x0 - L.width * .5f;
                right = x0 + L.width * .5f;
            } else {
                left  = riding ? std::max(px, x0) : x0;
                right = std::max(x1, x0 + L.width);
            }
            if (right <= left || left > viewR) continue;

            quad(n, left, right, yLo, yHi, c);
            ++drawnCount;

            if (!riding) {
                ccColor4F m = c;
                if (L.edgeMarker) {
                    m.a = std::clamp(c.a * 2.4f + 0.12f, 0.f, 1.f);
                    quad(n, left, left + std::max(1.5f, L.width * 0.4f), yLo, yHi, m);
                }
                if (L.pressBadge) {
                    m.a = std::clamp(c.a * 3.2f + 0.4f, 0.f, 1.f);
                    square(n, left, h.player2 ? p2Y : p1Y, half, thick, m);
                }
            }
        }

        if (L.showPlayer)
            quad(n, px - L.width * .5f, px + L.width * .5f, yLo, yHi, L.player);

        if (L.playerSquare) {
            ccColor4F pc = L.player;
            pc.a = std::clamp(pc.a * 1.6f + 0.2f, 0.f, 1.f);
            square(n, px, p1Y, half * 1.35f, thick, pc);
            if (p2Live() && m_player2)
                square(n, m_player2->getPositionX(), p2Y, half * 1.35f, thick, pc);
        }
    }

    void drawLaneCircles(double now, Look const& L) {
        auto f = m_fields.self();
        auto n = f->lane;
        n->clear();
        hideSprites();

        const auto win = CCDirector::get()->getWinSize();
        const float k     = std::clamp(L.laneScale, 0.4f, 2.5f);
        const bool  split = p2Live() && L.splitLane;
        const int   cols  = split ? 2 : 1;
        const float colW  = L.laneMiddle ? win.height * 0.132f * k
                                         : win.width  * 0.082f * k;
        const float total = cols * colW;
        const float left  = (L.laneMiddle || L.laneLeft)
                          ? 20.f : win.width - 20.f - total;
        const float dia   = colW * 0.86f;
        const float inner = dia * 0.84f;
        const float hitY  = win.height * 0.10f + dia * 0.5f;
        const float midRoom = std::max(60.f, win.width * (1.f - L.midHit) - 24.f);
        const float topY  = hitY + (L.laneMiddle
                                    ? std::min(midRoom, win.width * 0.88f * k)
                                    : win.height * 0.80f * k);
        const float span  = std::max(1.f, topY - hitY);
        const ccColor4F WHITE = { 1.f, 1.f, 1.f, 0.95f };

        auto colX = [&](bool p2) {
            return left + colW * 0.5f + ((split && p2) ? colW : 0.f);
        };

        f->lbX0 = left; f->lbX1 = left + total;
        f->lbY0 = hitY - dia * 0.7f; f->lbY1 = topY;
        f->lbSet = true;

        auto lY = [&](float y) { return L.flipLane ? win.height - y : y; };
        if (L.laneMiddle) {
            const float band = total;
            const float bandBot = win.height - win.height * 0.025f - band;
            if (f->verdict) f->verdict->setPosition({ win.width * .5f, bandBot - 14.f });
            if (f->tally)   f->tally->setPosition({ win.width * .5f, bandBot - 32.f });
        } else {
            if (f->verdict) f->verdict->setPosition({ left + total * .5f, lY(hitY - dia * 0.9f) });
            if (f->tally)   f->tally->setPosition({ left + total * .5f, lY(hitY - dia * 1.25f) });
        }
        if (!L.showLane) return;

        quad(n, left, left + total, hitY - dia * 0.7f, topY, { 0.f, 0.f, 0.f, 0.45f });
        const ccColor4F rule = { 0.85f, 0.95f, 1.f, 0.85f };
        quad(n, left - 2.f, left, hitY - dia * 0.7f, topY, rule);
        quad(n, left + total, left + total + 2.f, hitY - dia * 0.7f, topY, rule);

        f->noteAtLine = false;

        const double perfSec = L.perfectSec;
        auto yOfT = [&](double t) { return hitY + float((t - now) / L.laneWindow) * span; };

        auto solidRing = [&](float cx, float cy, float r, float thick, ccColor4F c) {
            constexpr int SEG = 40;
            constexpr float TAU = 6.2831853f;
            for (int i = 0; i < SEG; ++i) {
                const float b0 = float(i)     * TAU / SEG;
                const float b1 = float(i + 1) * TAU / SEG;
                stroke(n, { cx + r * std::cos(b0), cy + r * std::sin(b0) },
                          { cx + r * std::cos(b1), cy + r * std::sin(b1) }, thick, c);
            }
        };

        for (int pass = 0; pass < 2; ++pass) {
            int seen = 0;
            for (size_t i = f->cursor; i < f->holds.size(); ++i) {
                auto const& h = f->holds[i];
                if (f->state[i] == kDone) continue;
                if (skipP2(h)) continue;
                if (seen >= L.maxNotes) break;

                const double t0 = double(h.start) / f->fps;
                const double t1 = double(h.end) / f->fps;
                if ((t0 - now) / L.laneWindow > 1.0) break;

                const bool tap    = h.length() <= tapFrames(f->fps);
                const bool active = f->state[i] == kActive;
                const double uEnd = (t1 - now) / L.laneWindow;
                if ((tap ? (t0 - now) / L.laneWindow : uEnd) < -0.25) continue;

                const float cx = colX(h.player2);
                const float y0 = std::max(yOfT(t0), hitY);
                if (y0 > topY + dia) continue;
                ++seen;

                const bool onTime = f->state[i] == kPending && std::abs(t0 - now) <= perfSec;

                ccColor4F body = h.player2 ? L.laneP2 : L.lane;
                body.a = std::clamp(body.a * 2.4f + 0.25f, 0.f, 1.f);
                if (active) body = lighten(body, 1.25f);

                if (pass == 0) {
                    if (tap) continue;
                    if (onTime || active) f->noteAtLine = true;
                    ccColor4F fill = onTime ? ccColor4F{ 1.f, 1.f, 1.f, 1.f } : body;
                    const float y1 = std::max(std::min(yOfT(t1), topY), y0);
                    stadium(n, cx, y0, y1, dia, WHITE);
                    stadium(n, cx, y0, y1, inner, fill);
                } else {
                    if (!tap) continue;
                    if (onTime) f->noteAtLine = true;
                    ccColor4F fill = onTime ? ccColor4F{ 1.f, 1.f, 1.f, 1.f } : body;
                    placeCircle(take(f->discs, f->discUsed, kDisc), cx, y0, dia, WHITE);
                    placeCircle(take(f->discs, f->discUsed, kDisc), cx, y0, inner, fill);
                }
            }
        }

        const double age = f->levelTime - f->flashAt;
        ccColor4F ring = { 0.88f, 0.90f, 0.94f, 0.85f };
        if (age >= 0 && age < kFlashTime)
            ring = f->flashCol;
        else if (f->noteAtLine)
            ring = { 1.f, 1.f, 1.f, 1.f };

        for (int i = 0; i < cols; ++i)
            solidRing(left + colW * 0.5f + i * colW, hitY, dia * 0.5f, dia * 0.032f, ring);
    }

    void drawLaneFlat(double now, Look const& L) {
        auto f = m_fields.self();
        auto n = f->lane;
        n->clear();
        hideSprites();

        const auto win = CCDirector::get()->getWinSize();
        const float k     = std::clamp(L.laneScale, 0.4f, 2.5f);
        const bool  split = p2Live() && L.splitLane;
        const int   cols  = split ? 2 : 1;
        const float colW  = win.height * 0.104f * k;
        const float total = cols * colW;
        const float left  = 20.f;
        const float hitY  = win.height * 0.10f;
        const float topY  = hitY + win.width * 0.70f * k;
        const float span  = std::max(1.f, topY - hitY);

        const float rail  = colW * 0.045f;
        const float headW = colW * 0.075f;
        const float recW  = colW * 0.055f;
        const float ext   = colW * 0.10f;

        f->lbX0 = left - ext; f->lbX1 = left + total + ext;
        f->lbY0 = hitY - recW * 2.8f; f->lbY1 = topY;
        f->lbSet = true;

        auto lY = [&](float y) { return L.flipLane ? win.height - y : y; };
        if (f->verdict) f->verdict->setPosition({ left + total * .5f, lY(hitY - colW * 0.5f) });
        if (f->tally)   f->tally->setPosition({ left + total * .5f, lY(hitY - colW * 0.85f) });
        if (!L.showLane) return;

        auto colBase = [&](bool p2) { return left + ((split && p2) ? colW : 0.f); };

        ccColor4F railCol = L.lane;
        railCol.a = std::clamp(railCol.a * 1.9f + 0.15f, 0.f, 1.f);
        for (int i = 0; i <= cols; ++i) {
            const float x = left + float(i) * colW;
            quad(n, x - rail * .5f, x + rail * .5f, hitY, topY, railCol);
        }

        f->noteAtLine = false;

        const double perfSec = L.perfectSec;
        auto yOfT = [&](double t) { return hitY + float((t - now) / L.laneWindow) * span; };

        int seen = 0;
        for (size_t i = f->cursor; i < f->holds.size(); ++i) {
            auto const& h = f->holds[i];
            if (f->state[i] == kDone) continue;
            if (skipP2(h)) continue;
            if (seen >= L.maxNotes) break;

            const double t0 = double(h.start) / f->fps;
            const double t1 = double(h.end) / f->fps;
            if ((t0 - now) / L.laneWindow > 1.0) break;

            const bool tap    = h.length() <= tapFrames(f->fps);
            const bool active = f->state[i] == kActive;
            const double uEnd = (t1 - now) / L.laneWindow;
            if ((tap ? (t0 - now) / L.laneWindow : uEnd) < -0.25) continue;

            const float x0 = colBase(h.player2);
            const float y0 = std::max(yOfT(t0), hitY);
            if (y0 > topY) continue;
            ++seen;

            const bool onTime = f->state[i] == kPending && std::abs(t0 - now) <= perfSec;
            if (onTime || active) f->noteAtLine = true;

            ccColor4F edge = h.player2 ? L.laneP2 : L.lane;
            edge.a = std::clamp(edge.a * 2.3f + 0.25f, 0.f, 1.f);
            if (active) edge = lighten(edge, 1.2f);
            ccColor4F fill = edge;
            fill.a *= 0.42f;

            const float y1 = tap ? y0 + headW : std::min(yOfT(t1), topY);
            const float bx0 = x0 + colW * 0.10f;
            const float bx1 = x0 + colW * 0.90f;

            if (y1 > y0 + 0.5f) {
                const float b = colW * 0.028f;
                quad(n, bx0, bx1, y0, y1, fill);
                quad(n, bx0, bx0 + b, y0, y1, edge);
                quad(n, bx1 - b, bx1, y0, y1, edge);
                quad(n, bx0, bx1, y0, y0 + b, edge);
                quad(n, bx0, bx1, y1 - b, y1, edge);
            }

            ccColor4F head = onTime ? ccColor4F{ 1.f, 1.f, 1.f, 1.f }
                                    : ccColor4F{ 0.86f, 0.88f, 0.92f, edge.a };
            quad(n, x0 - ext * .35f, x0 + colW + ext * .35f, y0, y0 + headW, head);
            quad(n, x0 + colW * 0.16f, x0 + colW * 0.84f,
                 y0 + headW * 0.22f, y0 + headW * 0.78f, fill);
        }

        const double age = f->levelTime - f->flashAt;
        ccColor4F bar = { 1.f, 1.f, 1.f, 0.95f };
        if (age >= 0 && age < kFlashTime) bar = f->flashCol;
        else if (f->noteAtLine) bar = { 1.f, 1.f, 1.f, 1.f };

        const float rx0 = left - ext;
        const float rx1 = left + total + ext;
        const float ry0 = hitY - recW * 2.6f;
        const float ry1 = hitY + recW * 2.6f;
        const float rt  = colW * 0.034f;
        quad(n, rx0, rx1, ry0, ry0 + rt, bar);
        quad(n, rx0, rx1, ry1 - rt, ry1, bar);
        quad(n, rx0, rx0 + rt, ry0, ry1, bar);
        quad(n, rx1 - rt, rx1, ry0, ry1, bar);
    }

    void drawLane(double now, Look const& L) {
        if (L.laneMiddle)  { drawLaneFlat(now, L); return; }
        if (L.circleNotes) { drawLaneCircles(now, L); return; }
        hideSprites();
        auto f = m_fields.self();
        auto n = f->lane;
        n->clear();

        const auto win = CCDirector::get()->getWinSize();
        const float k = std::clamp(L.laneScale, 0.4f, 2.5f);
        const float halfBot = (L.laneMiddle ? win.height * 0.066f
                                            : win.width  * 0.041f) * k;
        const float cx = L.laneMiddle ? halfBot + 20.f
                       : (L.laneLeft ? win.width * 0.115f : win.width * 0.885f);
        const float hitY = win.height * 0.215f;
        const float topY = hitY + (L.laneMiddle ? win.width * 0.80f
                                                : win.height * 0.45f) * k;
        const float span = std::max(1.f, topY - hitY);
        const float railBot = (L.laneMiddle ? win.height * 0.009f
                                            : win.width  * 0.0055f) * k;
        const float rungBot = span * 0.062f;

        const float depth = std::clamp(L.laneDepth, 0.2f, 4.f);
        const float sTop  = 1.f / (1.f + depth);
        auto scaleAt = [&](double u) { return 1.f / (1.f + depth * float(u)); };
        auto yOf     = [&](float s) { return hitY + span * (1.f - s) / (1.f - sTop); };

        f->lbX0 = cx - halfBot; f->lbX1 = cx + halfBot;
        f->lbY0 = hitY - win.height * 0.02f; f->lbY1 = topY;
        f->lbSet = true;

        auto lY = [&](float y) { return L.flipLane ? win.height - y : y; };
        if (f->verdict) f->verdict->setPosition({ cx, lY(hitY - win.height * 0.055f) });
        if (f->tally)   f->tally->setPosition({ cx, lY(hitY - win.height * 0.095f) });

        if (!L.showLane) return;

        const int held = f->holdMask.load(std::memory_order_acquire);
        const bool anyHeld = held != 0;

        ccColor4F rail = lighten(L.lane, 1.0f);
        rail.a = std::clamp(rail.a * 1.9f + 0.10f, 0.f, 1.f);
        ccColor4F face   = rail;
        ccColor4F faceP2 = L.laneP2;
        faceP2.a = rail.a;
        ccColor4F top    = lighten(rail, 1.45f);
        ccColor4F topP2  = lighten(faceP2, 1.45f);
        ccColor4F shade  = lighten(rail, 0.42f);
        ccColor4F shadeP2 = lighten(faceP2, 0.42f);
        ccColor4F bodyC   = lighten(rail, 0.55f);
        ccColor4F bodyP2  = lighten(faceP2, 0.55f);

        {
            const float ht = halfBot * sTop, rt = railBot * sTop;
            poly(n, { cx - halfBot, hitY }, { cx - halfBot + railBot, hitY },
                    { cx - ht + rt, topY }, { cx - ht, topY }, rail);
            poly(n, { cx + halfBot - railBot, hitY }, { cx + halfBot, hitY },
                    { cx + ht, topY }, { cx + ht - rt, topY }, rail);
        }

        const double perfSec = L.perfectSec;
        const double okSec   = L.okSec;
        auto yForSec = [&](double sec) { return yOf(scaleAt(sec / L.laneWindow)); };
        {
            ccColor4F okBand = L.lane;
            okBand.a = std::clamp(okBand.a * 0.55f, 0.f, 1.f);
            quad(n, cx - halfBot * 0.94f, cx + halfBot * 0.94f,
                    hitY, yForSec(okSec), okBand);

            ccColor4F perfBand = L.player;
            perfBand.a = std::clamp(std::max(L.player.a, 0.5f) * 0.75f, 0.f, 1.f);
            quad(n, cx - halfBot * 0.98f, cx + halfBot * 0.98f,
                    hitY, hitY + rungBot, perfBand);
        }

        f->noteAtLine = false;

        for (size_t i = f->cursor; i < f->holds.size(); ++i) {
            auto const& h = f->holds[i];
            if (f->state[i] == kDone) continue;
            if (skipP2(h)) continue;

            const double t0 = double(h.start) / f->fps;
            const double t1 = double(h.end) / f->fps;
            double u0 = (t0 - now) / L.laneWindow;
            if (u0 > 1.0) break;

            const bool tap = h.length() <= tapFrames(f->fps);
            const bool active = f->state[i] == kActive;
            const double uEnd = (t1 - now) / L.laneWindow;

            if ((tap ? u0 : uEnd) < -0.25) continue;
            u0 = std::max(u0, 0.0);

            const float s0 = scaleAt(u0);
            const float y0 = yOf(s0);
            const float hw0 = halfBot * s0;

            ccColor4F fc = h.player2 ? faceP2 : face;
            ccColor4F tc = h.player2 ? topP2 : top;
            ccColor4F sc = h.player2 ? shadeP2 : shade;
            ccColor4F bc = h.player2 ? bodyP2 : bodyC;
            if (active) {
                fc = lighten(fc, 1.5f);
                tc = lighten(tc, 1.5f);
                bc = lighten(bc, 1.5f);
                f->noteAtLine = true;
            }

            const bool onTime = f->state[i] == kPending && std::abs(t0 - now) <= perfSec;
            if (onTime) {
                fc = { 1.f, 1.f, 1.f, std::clamp(fc.a * 1.8f + 0.25f, 0.f, 1.f) };
                tc = fc;
            }

            float colC = cx, colH = hw0;
            if (p2Live() && L.splitLane) {
                colH = hw0 * 0.47f;
                colC = cx + (h.player2 ? hw0 * 0.53f : -hw0 * 0.53f);
            }

            const float th = rungBot * s0;
            const float capTop = y0 + th * 1.34f;
            if (onTime) f->noteAtLine = true;

            if (onTime) {
                ccColor4F halo = fc;
                halo.a *= 0.45f;
                quad(n, colC - colH * 1.22f, colC + colH * 1.22f,
                        y0 - th * 0.55f, capTop + th * 0.4f, halo);
            }
            quad(n, colC - colH, colC + colH, y0 - th * 0.16f, y0, sc);
            quad(n, colC - colH, colC + colH, y0, y0 + th, fc);
            quad(n, colC - colH, colC + colH, y0 + th, capTop, tc);

            if (!tap) {
                const double u1 = std::clamp(uEnd, u0, 1.0);
                const float s1 = scaleAt(u1);
                const float y1 = std::max(yOf(s1), capTop + th * 0.4f);

                float colH1 = halfBot * s1;
                float colC1 = cx;
                if (p2Live() && L.splitLane) {
                    colC1 = cx + (h.player2 ? colH1 * 0.53f : -colH1 * 0.53f);
                    colH1 *= 0.47f;
                }
                const float bw0 = colH * kBodyWidth;
                const float bw1 = colH1 * kBodyWidth;

                poly(n, { colC - bw0, capTop }, { colC + bw0, capTop },
                        { colC1 + bw1, y1 }, { colC1 - bw1, y1 }, bc);
                quad(n, colC1 - bw1, colC1 + bw1, y1, y1 + rungBot * s1 * 0.30f,
                     lighten(bc, 1.45f));
            }
        }

        const double age = f->levelTime - f->flashAt;
        ccColor4F bar = L.player;
        bar.a = std::max(bar.a, 0.75f);
        if (f->noteAtLine) bar = { 1.f, 1.f, 1.f, 1.f };
        if (age >= 0 && age < kFlashTime) {
            const float m = 1.f - float(age / kFlashTime) * 0.35f;
            bar = { f->flashCol.r * m, f->flashCol.g * m, f->flashCol.b * m, 1.f };
        }
        const float pad = halfBot * 0.10f;
        const float barH = span * 0.022f;
        quad(n, cx - halfBot - pad, cx + halfBot + pad, hitY - barH, hitY + barH, bar);

        ccColor4F chev = anyHeld || (age >= 0 && age < kFlashTime)
                       ? bar : ccColor4F{ 0.78f, 0.80f, 0.82f, std::max(L.player.a, 0.6f) };
        const float cs = halfBot * 0.42f;
        const float ct = halfBot * 0.10f;
        const float gap = halfBot * 0.18f;
        const float lx = cx - halfBot - pad - gap;
        const float rx = cx + halfBot + pad + gap;
        stroke(n, { lx - cs, hitY + cs }, { lx, hitY }, ct, chev);
        stroke(n, { lx - cs, hitY - cs }, { lx, hitY }, ct, chev);
        stroke(n, { rx + cs, hitY + cs }, { rx, hitY }, ct, chev);
        stroke(n, { rx + cs, hitY - cs }, { rx, hitY }, ct, chev);
    }
};

class $modify(IndicatorInput, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
        if (button != 1) return;
        auto pl = PlayLayer::get();
        if (!pl || pl != static_cast<GJBaseGameLayer*>(this)) return;
        if (!pl->m_player1) return;
        static_cast<IndicatorLayer*>(pl)->onPlayerInput(down, !isPlayer1);
    }
};

class MacroPopup : public CCLayerColor, public FLAlertLayerProtocol {
    CCNode*        m_panel = nullptr;
    CCMenu*        m_rows  = nullptr;
    CCLabelBMFont* m_info  = nullptr;
    int            m_page  = 0;
    std::vector<CCLabelBMFont*> m_labels;

    static constexpr int   kPerPage = 5;
    static constexpr float kW = 380.f;
    static constexpr float kH = 290.f;

    static CCMenuItemSpriteExtra* mkBtn(char const* text, float w,
                                        CCObject* t, SEL_MenuHandler sel) {
        auto spr = ButtonSprite::create(text);
        if (spr && spr->getContentSize().width > w)
            spr->setScale(w / spr->getContentSize().width);
        return CCMenuItemSpriteExtra::create(spr, t, sel);
    }

public:
    static MacroPopup* create() {
        auto ret = new MacroPopup();
        if (ret && ret->build()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    bool build() {
        if (!this->initWithColor({ 0, 0, 0, 150 })) return false;
        const auto win = CCDirector::get()->getWinSize();

        auto panel = cocos2d::extension::CCScale9Sprite::create("GJ_square01.png");
        if (!panel) return false;
        panel->setContentSize({ kW, kH });
        panel->setPosition({ win.width * .5f, win.height * .5f });
        this->addChild(panel);
        m_panel = panel;

        const float bx = win.width * .5f - kW * .5f;
        const float by = win.height * .5f - kH * .5f;

        auto title = CCLabelBMFont::create("Click Guide", "goldFont.fnt");
        if (title) {
            title->setPosition({ win.width * .5f, by + kH - 22.f });
            title->setScale(0.8f);
            this->addChild(title);
        }

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        menu->setTouchPriority(-600);
        this->addChild(menu);

        if (auto x = CCSprite::createWithSpriteFrameName("GJ_closeBtn_001.png")) {
            x->setScale(0.7f);
            auto b = CCMenuItemSpriteExtra::create(x, this, menu_selector(MacroPopup::onClose));
            b->setPosition({ bx + 16.f, by + kH - 16.f });
            menu->addChild(b);
        }

        auto bImport  = mkBtn("Import Macro", 96.f, this, menu_selector(MacroPopup::onImport));
        auto bRefresh = mkBtn("Refresh", 62.f, this, menu_selector(MacroPopup::onRefresh));
        auto bSet     = mkBtn("Settings", 70.f, this, menu_selector(MacroPopup::onSettings));
        bImport->setPosition({ bx + kW * .24f, by + kH - 54.f });
        bRefresh->setPosition({ bx + kW * .55f, by + kH - 54.f });
        bSet->setPosition({ bx + kW * .82f, by + kH - 54.f });
        menu->addChild(bImport);
        menu->addChild(bRefresh);
        menu->addChild(bSet);

        auto prev = mkBtn("<", 26.f, this, menu_selector(MacroPopup::onPrev));
        auto next = mkBtn(">", 26.f, this, menu_selector(MacroPopup::onNext));
        prev->setPosition({ bx + 26.f, by + 62.f });
        next->setPosition({ bx + kW - 26.f, by + 62.f });
        menu->addChild(prev);
        menu->addChild(next);

        auto bAlign = mkBtn("Align", 56.f, this, menu_selector(MacroPopup::onAlign));
        auto bMinus = mkBtn("-1f", 30.f, this, menu_selector(MacroPopup::onMinus));
        auto bPlus  = mkBtn("+1f", 30.f, this, menu_selector(MacroPopup::onPlus));
        auto bZero  = mkBtn("Reset", 50.f, this, menu_selector(MacroPopup::onZero));
        bAlign->setPosition({ bx + kW * 0.17f, by + 20.f });
        bMinus->setPosition({ bx + kW * 0.41f, by + 20.f });
        bPlus->setPosition({ bx + kW * 0.56f, by + 20.f });
        bZero->setPosition({ bx + kW * 0.82f, by + 20.f });
        menu->addChild(bAlign);
        menu->addChild(bMinus);
        menu->addChild(bPlus);
        menu->addChild(bZero);

        m_rows = CCMenu::create();
        m_rows->setPosition({ 0.f, 0.f });
        m_rows->setTouchPriority(-610);
        this->addChild(m_rows);

        m_info = CCLabelBMFont::create("", "chatFont.fnt");
        if (m_info) {
            m_info->setScale(0.46f);
            m_info->setPosition({ win.width * .5f, by + 42.f });
            this->addChild(m_info);
        }

        this->setTouchEnabled(true);
        this->setKeypadEnabled(true);
        refresh();
        return true;
    }

    void keyBackClicked() override { onClose(nullptr); }

    GJGameLevel* level() {
        auto pl = PlayLayer::get();
        return pl ? pl->m_level : nullptr;
    }

    void refresh() {
        clearLabels();
        if (m_rows) m_rows->removeAllChildren();
        const auto entries = listMacros();
        const auto picked = pickedMacro(level());

        const int pages = std::max(1, int((entries.size() + kPerPage - 1) / kPerPage));
        m_page = std::clamp(m_page, 0, pages - 1);

        const auto win = CCDirector::get()->getWinSize();
        const float bx = win.width * .5f - kW * .5f;
        const float by = win.height * .5f - kH * .5f;
        const float top = by + kH - 84.f;

        for (int r = 0; r < kPerPage; ++r) {
            const size_t idx = size_t(m_page * kPerPage + r);
            if (idx >= entries.size()) break;
            auto const& e = entries[idx];
            const float y = top - 27.f * float(r);
            const bool on = (e.file == picked);

            auto name = CCLabelBMFont::create(e.file.c_str(), "chatFont.fnt");
            if (name) {
                name->setAnchorPoint({ 0.f, 0.5f });
                name->setScale(0.5f);
                if (name->getContentSize().width * 0.5f > kW - 130.f && name->getContentSize().width > 0.f)
                    name->setScale((kW - 130.f) / name->getContentSize().width);
                name->setPosition({ bx + 16.f, y });
                name->setColor(on ? ccColor3B{ 110, 255, 150 } : ccColor3B{ 235, 235, 235 });
                this->addChild(name);
                m_labels.push_back(name);
            }

            auto btn = mkBtn(on ? "Loaded" : "Load", 54.f, this,
                             menu_selector(MacroPopup::onLoad));
            if (btn && m_rows) {
                btn->setPosition({ bx + kW - 44.f, y });
                btn->setTag(int(idx));
                m_rows->addChild(btn);
            }
        }

        if (!m_info) return;

        if (entries.empty()) {
            m_info->setString("No macros in the folder (.gdr2 .gdr .xd .slc)");
        } else {
            auto it = std::find_if(entries.begin(), entries.end(),
                                   [&](MacroEntry const& e) { return e.file == picked; });
            if (it == entries.end()) {
                m_info->setString(fmt::format("{} macros, page {}/{}",
                                              entries.size(), m_page + 1, pages).c_str());
            } else {
                auto l = layer();
                const int off = l ? l->currentOffset() : 0;
                m_info->setString(fmt::format("{} - {} inputs @ {:.0f} FPS - offset {:+d}f",
                                              it->file, it->inputs, it->fps, off).c_str());
            }
        }
    }

    void clearLabels() {
        for (auto l : m_labels) {
            if (l && l->getParent()) l->removeFromParent();
        }
        m_labels.clear();
    }

    IndicatorLayer* layer() {
        auto pl = PlayLayer::get();
        return pl ? static_cast<IndicatorLayer*>(pl) : nullptr;
    }

    void onAlign(CCObject*) {
        auto l = layer();
        if (!l) return;

        if (l->canPatternAlign()) {
            const int off = l->alignByPattern();
            if (off != INT_MIN) {
                refresh();
                FLAlertLayer::create("Align",
                    "Matched the rhythm of your clicks against the macro and locked it on.",
                    "OK")->show();
                return;
            }
        }

        if (!l->canAlign()) {
            FLAlertLayer::create(
                "Align",
                "Align needs real clicks from you first. Play the section through once, "
                "then come back and hit Align.",
                "OK")->show();
            return;
        }
        const int off = l->alignToFirstClick();
        if (off == INT_MIN) {
            FLAlertLayer::create("Align",
                "Could not align. Your click and the macro's first press were too far apart.",
                "OK")->show();
            return;
        }
        refresh();
    }

    void nudge(int by) {
        auto l = layer();
        if (!l) return;
        l->setOffset(l->currentOffset() + by);
        refresh();
    }

    void onMinus(CCObject*) { nudge(-1); }
    void onPlus(CCObject*)  { nudge(+1); }
    void onZero(CCObject*) {
        auto l = layer();
        if (!l) return;
        l->setOffset(0);
        refresh();
    }

    void onPrev(CCObject*) { --m_page; refresh(); }
    void onNext(CCObject*) { ++m_page; refresh(); }
    void onRefresh(CCObject*) { refresh(); }

    void onLoad(CCObject* sender) {
        if (!sender) return;
        const auto entries = listMacros();
        const int idx = sender->getTag();
        if (idx < 0 || idx >= int(entries.size())) return;

        auto lvl = level();
        const bool already = pickedMacro(lvl) == entries[idx].file;
        setPickedMacro(lvl, already ? "" : entries[idx].file);

        if (auto pl = PlayLayer::get()) {
            static_cast<IndicatorLayer*>(pl)->reloadMacro();
        }
        refresh();
    }

    static std::string adoptMacro(std::filesystem::path const& src) {
        auto name = src.filename();
        if (name.empty()) return {};

        if (!fmts::knownExtension(name.extension().string())) {
            name += ".gdr2";
        }

        std::error_code ec;
        auto dest = macroDir() / name;
        for (int n = 2; std::filesystem::exists(dest, ec) && n < 100; ++n) {
            auto stem = name.stem().string() + " (" + std::to_string(n) + ")";
            dest = macroDir() / (stem + name.extension().string());
        }

        std::filesystem::copy_file(src, dest, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            log::warn("could not copy {} in: {}", src.string(), ec.message());
            return {};
        }
        return dest.filename().string();
    }

    void onImport(CCObject*) {
#ifdef GEODE_IS_WINDOWS
        const bool opened = geode::utils::file::openFolder(macroDir());
        if (opened) {
            FLAlertLayer::create(
                "Import Macro",
                "Drop your <cg>.gdr2</c>, <cg>.gdr</c>, <cg>.xd</c> or "
                "<cg>.slc</c> files into the folder that just opened, then "
                "press <cy>Refresh</c>.",
                "OK")->show();
            return;
        }
        FLAlertLayer::create(this,
            "Import Macro",
            ("Could not open the folder from here. Copy your macros in with a "
             "file manager, then press <cy>Refresh</c>:\n\n<cl>"
             + macroDir().string() + "</c>"),
            "OK", "Copy Path")->show();
#else
        Ref<MacroPopup> self = this;

        file::FilePickOptions::Filter filter;
        filter.description = "Macros";
        filter.files = { "*.gdr2", "*.gdr", "*.xd", "*.slc" };

        file::FilePickOptions options;
        options.filters = { filter };

        geode::async::spawn(
            file::pickMany(options),
            [self](file::PickManyResult result) {
                if (!result) {
                    log::warn("file picker failed: {}", result.unwrapErr());
                    return;
                }

                const auto files = std::move(result).unwrap();
                if (files.empty()) return;

                std::vector<std::string> added, rejected;
                for (auto const& src : files) {
                    const auto data = readFile(src);
                    if (data.empty() || !fmts::parseAny(data)) {
                        rejected.push_back(src.filename().string());
                        continue;
                    }
                    auto saved = adoptMacro(src);
                    if (saved.empty()) rejected.push_back(src.filename().string());
                    else               added.push_back(std::move(saved));
                }

                for (auto const& a : added)    log::info("imported {}", a);
                for (auto const& r : rejected) log::warn("not a macro, skipped: {}", r);

                if (self && self->getParent()) {
                    self->refresh();
                }

                std::string msg;
                if (!added.empty()) {
                    msg = "Imported <cg>" + std::to_string(added.size())
                        + "</c> macro" + (added.size() == 1 ? "" : "s") + ".";
                    if (added.size() == 1) msg += "\n\n<cl>" + added[0] + "</c>";
                }
                if (!rejected.empty()) {
                    if (!msg.empty()) msg += "\n\n";
                    msg += "<cr>" + std::to_string(rejected.size()) + "</c> file"
                         + (rejected.size() == 1 ? " was" : "s were")
                         + " not a macro this mod can read and "
                         + (rejected.size() == 1 ? "was" : "were") + " skipped.";
                }
                if (!msg.empty()) {
                    FLAlertLayer::create("Import Macro", msg.c_str(), "OK")->show();
                }
            });
#endif
    }

    void onSettings(CCObject*) {
#ifdef HAS_GEODE_UI
        geode::openSettingsPopup(Mod::get());
#else
        FLAlertLayer::create("Settings",
            "Open the Geode menu and find <cy>Click Indicators</c>.", "OK")->show();
#endif
    }

    void onClose(CCObject*) {
        clearLabels();
        this->removeFromParentAndCleanup(true);
    }
};

class $modify(IndicatorPause, PauseLayer) {
    void customSetup() override {
        PauseLayer::customSetup();

        CCNode* face = nullptr;
        for (auto nm : { "GJ_optionsBtn_001.png", "GJ_optionsBtn02_001.png",
                         "GJ_hammerBtn_001.png" }) {
            if (auto s = CCSprite::createWithSpriteFrameName(nm)) {
                face = s;
                break;
            }
        }
        if (face) face->setScale(0.75f);
        else      face = ButtonSprite::create("Guide");

        if (!face) return;

        auto btn = CCMenuItemSpriteExtra::create(
            face, this, menu_selector(IndicatorPause::onGuide));
        if (!btn) return;

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        menu->addChild(btn);
        btn->setPosition({ 34.f, 34.f });
        this->addChild(menu, 100);
    }

    void onGuide(CCObject*) {
        if (auto scene = CCDirector::get()->getRunningScene()) {
            if (auto p = MacroPopup::create()) {
                scene->addChild(p, 9999);
            }
        }
    }
};

$on_mod(Loaded) {
    log::info("macros go in {}", macroDir().string());
#ifdef HAS_CHEAT_API
    log::info("cheat api linked, the indicator will work");
#else
    log::warn("cheat api header missing at build time, the cheat indicator "
              "will do nothing");
#endif
}
