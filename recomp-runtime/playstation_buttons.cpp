// SPDX-License-Identifier: GPL-3.0-or-later
#include "playstation_buttons.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

namespace fs = std::filesystem;

enum class Glyph {
    Cross, Circle, Square, Triangle, L1, R1, L2, R2, Count,
};

constexpr size_t kGlyphCount = static_cast<size_t>(Glyph::Count);

/* The art files' names in the glyphs folder: Kenney's Input Prompts pack,
   PlayStation Series, Default. Each is a 64x64 PNG with straight alpha. */
const char *glyphFile(Glyph glyph)
{
    switch (glyph) {
    case Glyph::Cross: return "playstation_button_color_cross.png";
    case Glyph::Circle: return "playstation_button_color_circle.png";
    case Glyph::Square: return "playstation_button_color_square.png";
    case Glyph::Triangle: return "playstation_button_color_triangle.png";
    case Glyph::L1: return "playstation_trigger_l1.png";
    case Glyph::R1: return "playstation_trigger_r1.png";
    case Glyph::L2: return "playstation_trigger_l2.png";
    case Glyph::R2: return "playstation_trigger_r2.png";
    default: return "";
    }
}

/* One glyph's BGRA pixels, straight alpha, as the pack ships them. */
struct GlyphArt {
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> bgra;
    bool loaded() const { return width != 0u && height != 0u && !bgra.empty(); }
};

std::unordered_map<uint64_t, std::vector<Glyph>> rules;
std::array<GlyphArt, kGlyphCount> art;
std::array<std::atomic<bool>, kGlyphCount> warned{};
std::string glyphsFolder;
std::atomic<bool> playstation{false};
std::atomic<bool> keyboardActive{false};
std::atomic<uint32_t> promptGeneration{1u};
std::atomic<bool> hasRules{false};
std::atomic<bool> drawable{false};  // some rule has all its glyphs, so hashing textures can find one
std::atomic<bool> keyboardDrawable{false};  // some rule has all its glyphs mappable to keyboard bindings
std::atomic<bool> quietUndrawable{true};  // nothing to say, or said once already
std::mutex keyboardLabelsMutex;
std::array<std::string, RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT> keyboardLabels = {"Z", "X", "A", "S", "E", "R"};

/* 5x7 uppercase bitmap font for keyboard keycap icons ('#' = ink). */
const char *const *fontGlyph5x7(char ch)
{
    static const char *const kBlank[7] = {
        ".....", ".....", ".....", ".....", ".....", ".....", "....."
    };
    static const char *const kDash[7] = {
        ".....", ".....", ".....", "#####", ".....", ".....", "....."
    };
    static const char *const kDigits[10][7] = {
        {".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."}, // 0
        {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."}, // 1
        {".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####"}, // 2
        {"#####", "...#.", "..#..", "...#.", "....#", "#...#", ".###."}, // 3
        {"...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#."}, // 4
        {"#####", "#....", "####.", "....#", "....#", "#...#", ".###."}, // 5
        {"..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###."}, // 6
        {"#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..."}, // 7
        {".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###."}, // 8
        {".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.."}, // 9
    };
    static const char *const kLetters[26][7] = {
        {".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}, // A
        {"####.", "#...#", "#...#", "####.", "#...#", "#...#", "####."}, // B
        {".###.", "#...#", "#....", "#....", "#....", "#...#", ".###."}, // C
        {"###..", "#..#.", "#...#", "#...#", "#...#", "#..#.", "###.."}, // D
        {"#####", "#....", "#....", "####.", "#....", "#....", "#####"}, // E
        {"#####", "#....", "#....", "####.", "#....", "#....", "#...."}, // F
        {".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".####"}, // G
        {"#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}, // H
        {".###.", "..#..", "..#..", "..#..", "..#..", "..#..", ".###."}, // I
        {"..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.."}, // J
        {"#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#"}, // K
        {"#....", "#....", "#....", "#....", "#....", "#....", "#####"}, // L
        {"#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#"}, // M
        {"#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#", "#...#"}, // N
        {".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}, // O
        {"####.", "#...#", "#...#", "####.", "#....", "#....", "#...."}, // P
        {".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#"}, // Q
        {"####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#"}, // R
        {".####", "#....", "#....", ".###.", "....#", "....#", "####."}, // S
        {"#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."}, // T
        {"#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}, // U
        {"#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.."}, // V
        {"#...#", "#...#", "#...#", "#.#.#", "#.#.#", "##.##", "#...#"}, // W
        {"#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#"}, // X
        {"#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.."}, // Y
        {"#####", "....#", "...#.", "..#..", ".#...", "#....", "#####"}, // Z
    };
    const unsigned char u = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(ch)));
    if (u >= '0' && u <= '9') return kDigits[u - '0'];
    if (u >= 'A' && u <= 'Z') return kLetters[u - 'A'];
    if (u == '-') return kDash;
    return kBlank;
}

constexpr size_t kNoKeyboardGlyph = static_cast<size_t>(-1);

size_t glyphKeyboardIndex(Glyph glyph)
{
    switch (glyph) {
    case Glyph::Cross: return 0u;
    case Glyph::Circle: return 1u;
    case Glyph::Square: return 2u;
    case Glyph::Triangle: return 3u;
    case Glyph::L1:
    case Glyph::L2: return 4u;
    case Glyph::R1:
    case Glyph::R2: return 5u;
    default: return kNoKeyboardGlyph;
    }
}

std::string shortKeyLabel(const std::string &raw)
{
    if (raw.empty()) return "-";
    std::string up;
    for (char c : raw) up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    if (up == "SPACE") return "SPC";
    if (up == "ENTER") return "ENT";
    if (up == "BACKSPACE") return "BSP";
    if (up == "SHIFT") return "SHF";
    if (up == "CTRL") return "CTL";
    if (up == "LEFT") return "LFT";
    if (up == "RIGHT") return "RGT";
    if (up == "DOWN") return "DN";
    if (up.size() > 3u) up.resize(3u);
    return up;
}

/* Draws a crisp rounded 3D keycap with the bound key label inside a cell. */
void drawKeycapCell(std::vector<uint8_t> &pixels, uint32_t textureWidth, uint32_t textureHeight,
    const std::string &rawLabel, uint32_t cellLeft, uint32_t cellWidth)
{
    const uint32_t box = std::min(cellWidth, textureHeight);
    if (box < 8u) return;
    const uint32_t pad = std::max(1u, box / 12u);
    const uint32_t capW = box - pad * 2u;
    const uint32_t capH = box - pad * 2u;
    const uint32_t capLeft = cellLeft + (cellWidth - capW) / 2u;
    const uint32_t capTop = (textureHeight - capH) / 2u;
    const uint32_t radius = std::max(2u, capW / 6u);
    const uint32_t border = std::max(1u, capW / 16u);
    const uint32_t bevel = std::max(2u, capH / 10u);

    const auto setPixel = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x >= textureWidth || y >= textureHeight) return;
        const size_t at = (static_cast<size_t>(y) * textureWidth + x) * 4u;
        pixels[at + 0u] = b;
        pixels[at + 1u] = g;
        pixels[at + 2u] = r;
        pixels[at + 3u] = a;
    };

    const auto inRoundedRect = [](int x, int y, int w, int h, int r) -> bool {
        if (x < 0 || y < 0 || x >= w || y >= h) return false;
        int cx = 0, cy = 0;
        if (x < r && y < r) { cx = r - 1 - x; cy = r - 1 - y; }
        else if (x >= w - r && y < r) { cx = x - (w - r); cy = r - 1 - y; }
        else if (x < r && y >= h - r) { cx = r - 1 - x; cy = y - (h - r); }
        else if (x >= w - r && y >= h - r) { cx = x - (w - r); cy = y - (h - r); }
        else return true;
        return cx * cx + cy * cy <= r * r;
    };

    for (uint32_t y = 0u; y < capH; ++y) {
        for (uint32_t x = 0u; x < capW; ++x) {
            if (!inRoundedRect(static_cast<int>(x), static_cast<int>(y),
                    static_cast<int>(capW), static_cast<int>(capH), static_cast<int>(radius)))
                continue;
            const bool insideBorder = inRoundedRect(
                static_cast<int>(x) - static_cast<int>(border),
                static_cast<int>(y) - static_cast<int>(border),
                static_cast<int>(capW) - static_cast<int>(border * 2u),
                static_cast<int>(capH) - static_cast<int>(border * 2u),
                std::max(1, static_cast<int>(radius) - static_cast<int>(border)));
            if (!insideBorder) {
                setPixel(capLeft + x, capTop + y, 24u, 26u, 32u, 255u);
            } else if (y >= capH - border - bevel) {
                setPixel(capLeft + x, capTop + y, 150u, 156u, 168u, 255u);
            } else {
                const uint32_t faceH = capH > border * 2u + bevel ? capH - border * 2u - bevel : 1u;
                const uint32_t dy = y >= border ? y - border : 0u;
                const uint8_t shade = static_cast<uint8_t>(244u - std::min<uint32_t>(24u, dy * 24u / faceH));
                setPixel(capLeft + x, capTop + y, shade, shade, static_cast<uint8_t>(std::min(255, shade + 4)), 255u);
            }
        }
    }

    const std::string label = shortKeyLabel(rawLabel);
    const uint32_t count = static_cast<uint32_t>(label.size());
    const uint32_t availW = capW > border * 2u + 4u ? capW - border * 2u - 4u : 1u;
    const uint32_t availH = capH > border * 2u + bevel + 4u ? capH - border * 2u - bevel - 4u : 1u;
    const uint32_t baseW = count * 5u + (count > 1u ? count - 1u : 0u);
    const uint32_t scale = std::max(1u, std::min(availW / std::max(1u, baseW), availH / 7u));
    const uint32_t textW = baseW * scale;
    const uint32_t textH = 7u * scale;
    const uint32_t textLeft = capLeft + (capW > textW ? (capW - textW) / 2u : 0u);
    const uint32_t faceTop = capTop + border;
    const uint32_t faceHeight = capH > border * 2u + bevel ? capH - border * 2u - bevel : capH;
    const uint32_t textTop = faceTop + (faceHeight > textH ? (faceHeight - textH) / 2u : 0u);

    for (uint32_t ci = 0u; ci < count; ++ci) {
        const char *const *rows = fontGlyph5x7(label[ci]);
        const uint32_t gx = textLeft + ci * 6u * scale;
        for (uint32_t gy = 0u; gy < 7u; ++gy) {
            for (uint32_t col = 0u; col < 5u; ++col) {
                if (rows[gy][col] != '#') continue;
                for (uint32_t sy = 0u; sy < scale; ++sy)
                    for (uint32_t sx = 0u; sx < scale; ++sx)
                        setPixel(gx + col * scale + sx, textTop + gy * scale + sy, 22u, 24u, 30u, 255u);
            }
        }
    }
}

/* The game's 64x32 prompts: A/B, X/Y, and L/R. These are texture hashes, not
   retail images; the file beside the launcher adds other resolutions. */
void addBuiltInRules()
{
    rules[0x41b28f3648cd7b19ull] = {Glyph::Cross, Glyph::Circle};
    rules[0x63b8da55f36de4c2ull] = {Glyph::Square, Glyph::Triangle};
    rules[0x6d9306247838ceb2ull] = {Glyph::L1, Glyph::R1};
}

std::string trim(const std::string &text)
{
    const char *space = " \t\r\n";
    const size_t first = text.find_first_not_of(space);
    if (first == std::string::npos) return {};
    const size_t last = text.find_last_not_of(space);
    return text.substr(first, last - first + 1u);
}

std::string lowerAscii(std::string text)
{
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

bool parseGlyph(const std::string &name, Glyph &glyph)
{
    const std::string lower = lowerAscii(name);
    if (lower == "cross") glyph = Glyph::Cross;
    else if (lower == "circle") glyph = Glyph::Circle;
    else if (lower == "square") glyph = Glyph::Square;
    else if (lower == "triangle") glyph = Glyph::Triangle;
    else if (lower == "l1") glyph = Glyph::L1;
    else if (lower == "r1") glyph = Glyph::R1;
    else if (lower == "l2") glyph = Glyph::L2;
    else if (lower == "r2") glyph = Glyph::R2;
    else return false;
    return true;
}

void loadArt(const std::string &folder)
{
    for (size_t i = 0u; i < kGlyphCount; ++i) {
        art[i] = {};
        warned[i].store(false, std::memory_order_relaxed);
        const fs::path path = fs::u8path(folder) / glyphFile(static_cast<Glyph>(i));
        std::error_code error;
        if (!fs::is_regular_file(path, error)) continue;
        RecompTexturePackImage image;
        if (!recomp_texture_pack_read_png(path.u8string(), image) || image.levels.empty() ||
            image.width == 0u || image.height == 0u || image.width > 256u || image.height > 256u) {
            continue;
        }
        art[i].width = image.width;
        art[i].height = image.height;
        art[i].bgra = std::move(image.levels.front().bytes);
    }
}

/* Writes art into a square box inside the texture's cell, resampled by area:
   each destination texel averages the source texels it covers. */
void drawCell(std::vector<uint8_t> &pixels, uint32_t textureWidth, uint32_t textureHeight,
    const GlyphArt &glyph, uint32_t cellLeft, uint32_t cellWidth)
{
    const uint32_t box = std::min(cellWidth, textureHeight);
    if (box == 0u) return;
    const uint32_t boxLeft = cellLeft + (cellWidth - box) / 2u;
    const uint32_t boxTop = (textureHeight - box) / 2u;
    const double scaleX = static_cast<double>(glyph.width) / box;
    const double scaleY = static_cast<double>(glyph.height) / box;

    for (uint32_t y = 0u; y < box; ++y) {
        const double top = y, bottom = y + 1.0;
        const double sourceTop = top * scaleY, sourceBottom = bottom * scaleY;
        const uint32_t firstRow = static_cast<uint32_t>(sourceTop);
        const uint32_t lastRow = std::min(glyph.height, static_cast<uint32_t>(sourceBottom) + 1u);
        for (uint32_t x = 0u; x < box; ++x) {
            const double left = x, right = x + 1.0;
            const double sourceLeft = left * scaleX, sourceRight = right * scaleX;
            const uint32_t firstColumn = static_cast<uint32_t>(sourceLeft);
            const uint32_t lastColumn = std::min(glyph.width, static_cast<uint32_t>(sourceRight) + 1u);
            double weight = 0.0, alpha = 0.0, red = 0.0, green = 0.0, blue = 0.0;
            for (uint32_t sourceY = firstRow; sourceY < lastRow; ++sourceY) {
                const double rowWeight = std::min(sourceY + 1.0, sourceBottom) -
                    std::max(static_cast<double>(sourceY), sourceTop);
                if (rowWeight <= 0.0) continue;
                for (uint32_t sourceX = firstColumn; sourceX < lastColumn; ++sourceX) {
                    const double columnWeight = std::min(sourceX + 1.0, sourceRight) -
                        std::max(static_cast<double>(sourceX), sourceLeft);
                    if (columnWeight <= 0.0) continue;
                    const size_t at = (static_cast<size_t>(sourceY) * glyph.width + sourceX) * 4u;
                    const double texelAlpha = glyph.bgra[at + 3u] / 255.0;
                    const double texelWeight = rowWeight * columnWeight;
                    weight += texelWeight;
                    alpha += texelAlpha * texelWeight;
                    red += glyph.bgra[at + 2u] / 255.0 * texelAlpha * texelWeight;
                    green += glyph.bgra[at + 1u] / 255.0 * texelAlpha * texelWeight;
                    blue += glyph.bgra[at + 0u] / 255.0 * texelAlpha * texelWeight;
                }
            }
            if (weight <= 0.0 || alpha <= 0.0) continue;
            const size_t at = (static_cast<size_t>(boxTop + y) * textureWidth + boxLeft + x) * 4u;
            pixels[at + 0u] = static_cast<uint8_t>(std::lround(std::min(1.0, blue / alpha) * 255.0));
            pixels[at + 1u] = static_cast<uint8_t>(std::lround(std::min(1.0, green / alpha) * 255.0));
            pixels[at + 2u] = static_cast<uint8_t>(std::lround(std::min(1.0, red / alpha) * 255.0));
            pixels[at + 3u] = static_cast<uint8_t>(std::lround(std::min(1.0, alpha / weight) * 255.0));
        }
    }
}

/* After the rules and art change: without one complete rule the presenters
   need not hash textures. */
void updateDrawable()
{
    bool any = false;
    bool anyKeyboard = false;
    for (const auto &rule : rules) {
        bool complete = true;
        bool kbComplete = !rule.second.empty();
        for (Glyph glyph : rule.second) {
            complete = complete && art[static_cast<size_t>(glyph)].loaded();
            kbComplete = kbComplete && glyphKeyboardIndex(glyph) != kNoKeyboardGlyph;
        }
        any = any || complete;
        anyKeyboard = anyKeyboard || kbComplete;
    }
    hasRules.store(!rules.empty(), std::memory_order_relaxed);
    drawable.store(any, std::memory_order_relaxed);
    keyboardDrawable.store(anyKeyboard, std::memory_order_relaxed);
    quietUndrawable.store(any || rules.empty(), std::memory_order_relaxed);
}

} // namespace

void recomp_playstation_buttons_configure(const std::string &textures_folder,
    const std::string &art_folder)
{
    rules.clear();
    addBuiltInRules();
    glyphsFolder = art_folder;
    loadArt(art_folder);
    const fs::path path = fs::u8path(textures_folder) / "playstation-buttons.txt";
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        updateDrawable();
        return;
    }
    std::string line;
    unsigned line_number = 0u;
    while (std::getline(file, line)) {
        ++line_number;
        const std::string text = trim(line);
        if (text.empty() || text[0] == '#') continue;
        const size_t equals = text.find('=');
        std::vector<Glyph> glyphs;
        const std::string key_text = equals == std::string::npos ? std::string() : trim(text.substr(0u, equals));
        if (equals != std::string::npos) {
            const char *start = key_text.c_str();
            char *end = nullptr;
            const unsigned long long key = std::strtoull(start, &end, 16);
            if (key != 0u && end != start && *end == '\0' && key_text.size() <= 16u) {
                const std::string list = text.substr(equals + 1u);
                size_t at = 0u;
                while (at <= list.size()) {
                    const size_t comma = list.find(',', at);
                    const std::string name = trim(list.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
                    Glyph glyph;
                    if (name.empty() || !parseGlyph(name, glyph) || glyphs.size() == 8u) {
                        glyphs.clear();
                        break;
                    }
                    glyphs.push_back(glyph);
                    if (comma == std::string::npos) break;
                    at = comma + 1u;
                }
            }
        }
        if (glyphs.empty()) {
            std::fprintf(stderr, "recomp PlayStation buttons: %s:%u is not <key> = <glyph>[,<glyph>...]\n",
                path.u8string().c_str(), line_number);
            continue;
        }
        rules[static_cast<uint64_t>(std::strtoull(key_text.c_str(), nullptr, 16))] = glyphs;
    }
    updateDrawable();
}

void recomp_playstation_buttons_set_active(bool active)
{
    if (playstation.exchange(active, std::memory_order_relaxed) != active)
        promptGeneration.fetch_add(1u, std::memory_order_relaxed);
}

bool recomp_playstation_buttons_active(void)
{
    return playstation.load(std::memory_order_relaxed);
}

void recomp_playstation_buttons_set_keyboard_active(bool active)
{
    if (keyboardActive.exchange(active, std::memory_order_relaxed) != active)
        promptGeneration.fetch_add(1u, std::memory_order_relaxed);
}

bool recomp_playstation_buttons_keyboard_active(void)
{
    return keyboardActive.load(std::memory_order_relaxed);
}

void recomp_playstation_buttons_set_keyboard_labels(
    const char *const labels[RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT])
{
    if (labels == nullptr) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(keyboardLabelsMutex);
        for (size_t i = 0u; i < RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT; ++i) {
            const char *next = labels[i] != nullptr ? labels[i] : "";
            if (keyboardLabels[i] != next) {
                keyboardLabels[i] = next;
                changed = true;
            }
        }
    }
    if (changed) promptGeneration.fetch_add(1u, std::memory_order_relaxed);
}

uint32_t recomp_playstation_buttons_generation(void)
{
    return promptGeneration.load(std::memory_order_relaxed);
}

bool recomp_playstation_buttons_replacing(void)
{
    if (recomp_playstation_buttons_keyboard_active())
        return keyboardDrawable.load(std::memory_order_relaxed);
    if (!recomp_playstation_buttons_active()) return false;
    if (drawable.load(std::memory_order_relaxed)) return true;
    /* Said once a PlayStation pad is in use, so other pads stay quiet. The
       presenters call this, so it reads only the atomics configure sets. */
    if (!quietUndrawable.exchange(true, std::memory_order_relaxed))
        std::fprintf(stderr, "recomp PlayStation buttons: no prompt has all its glyphs; the game's own prompts stay\n");
    return false;
}

bool recomp_playstation_buttons_has_rule(uint64_t key)
{
    if (key == 0u || !hasRules.load(std::memory_order_relaxed)) return false;
    return rules.find(key) != rules.end();
}

bool recomp_playstation_buttons_image(uint64_t key, uint32_t width, uint32_t height,
    RecompTexturePackImage &out)
{
    const bool kb = recomp_playstation_buttons_keyboard_active();
    if ((!kb && !recomp_playstation_buttons_active()) || key == 0u || width == 0u || height == 0u)
        return false;
    const auto rule = rules.find(key);
    if (rule == rules.end()) return false;

    const unsigned count = static_cast<unsigned>(rule->second.size());
    const uint32_t cellWidth = width / count;
    if (cellWidth == 0u) return false;

    if (kb) {
        if (cellWidth < 8u || height < 8u) return false;
        for (Glyph glyph : rule->second)
            if (glyphKeyboardIndex(glyph) == kNoKeyboardGlyph) return false;
        std::array<std::string, RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT> labels;
        {
            std::lock_guard<std::mutex> lock(keyboardLabelsMutex);
            labels = keyboardLabels;
        }
        RecompTexturePackLevel level;
        level.width = width;
        level.height = height;
        level.pitch = width * 4u;
        level.bytes.assign(static_cast<size_t>(width) * height * 4u, 0u);
        for (unsigned i = 0u; i < count; ++i)
            drawKeycapCell(level.bytes, width, height, labels[glyphKeyboardIndex(rule->second[i])], i * cellWidth, cellWidth);
        out = {};
        out.format = RECOMP_TEXTURE_PACK_BGRA8;
        out.width = width;
        out.height = height;
        out.generate_mips = true;
        out.levels.clear();
        out.levels.push_back(std::move(level));
        return true;
    }

    /* All or nothing: a key whose art is missing keeps the game's own prompt
       rather than showing an Xbox icon beside a PlayStation one. */
    for (Glyph glyph : rule->second) {
        const size_t index = static_cast<size_t>(glyph);
        if (art[index].loaded()) continue;
        if (!warned[index].exchange(true, std::memory_order_relaxed)) {
            std::fprintf(stderr, "recomp PlayStation buttons: %s is missing; the game's own prompt stays\n",
                (fs::u8path(glyphsFolder) / glyphFile(glyph)).u8string().c_str());
        }
        return false;
    }

    RecompTexturePackLevel level;
    level.width = width;
    level.height = height;
    level.pitch = width * 4u;
    level.bytes.assign(static_cast<size_t>(width) * height * 4u, 0u);
    for (unsigned i = 0u; i < count; ++i)
        drawCell(level.bytes, width, height, art[static_cast<size_t>(rule->second[i])], i * cellWidth, cellWidth);
    out = {};
    out.format = RECOMP_TEXTURE_PACK_BGRA8;
    out.width = width;
    out.height = height;
    out.generate_mips = true;
    out.levels.clear();
    out.levels.push_back(std::move(level));
    return true;
}
