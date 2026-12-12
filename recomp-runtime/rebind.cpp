/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rebind.h"

#include "input_host_win32.h"

#include "settings_file.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

// Set on the game's thread, taken where pads are sampled.
// A request packs binding + 1 (0 for none) with the device (0 the keyboard, else a port + 1) above it.
constexpr int DEVICE_STEP = 0x100;
int makeRequest(unsigned binding, unsigned device) { return static_cast<int>(binding) + 1 + static_cast<int>(device) * DEVICE_STEP; }
unsigned requestBinding(int request) { return static_cast<unsigned>((request % DEVICE_STEP) - 1); }
unsigned requestDevice(int request) { return static_cast<unsigned>(request / DEVICE_STEP); }
std::atomic<int> listening{0}; // the binding to give the next press
std::atomic<int> resetting{0}; // the device to reset, as a request of binding 0
std::atomic<bool> changed{false};
std::atomic<bool> armed{false}; // the press that started listening is not the new one
// Only where pads are sampled.
bool settling;
bool held[RECOMP_INPUT_PORT_COUNT];

bool anyHeld(const RecompInputGamepad &pad)
{
    if (pad.buttons != 0u) return true;
    for (const std::uint8_t value : pad.analog_buttons)
        if (value > RECOMP_INPUT_ANALOG_DOWN) return true;
    return pad.thumb_lx > 16000 || pad.thumb_lx < -16000 || pad.thumb_ly > 16000 || pad.thumb_ly < -16000;
}

// Port 0's sample takes the keyboard's and the pads' fresh presses.
void listen(int request)
{
    const unsigned device = requestDevice(request);
    const int key = recomp_input_host_take_press(false);
    const bool anyPad = device == 0u || device == RECOMP_REBIND_ALL;
    const int button = anyPad ? recomp_input_host_take_press(true) : recomp_input_host_take_press_on(device - 1u);
    if (!armed) {
        armed = true; // the press that started listening, or anything still held
        return;
    }
    const int source = device == 0u ? key : button, other = device == 0u ? button : key;
    if (source >= 0) {
        char id[RECOMP_INPUT_PAD_ID_MAX];
        if (requestBinding(request) >= RECOMP_REBIND_MENU) {
            recomp_input_host_bind_menu_key(requestBinding(request) - RECOMP_REBIND_MENU, source);
            changed = true;
        } else if (device == 0u || device == RECOMP_REBIND_ALL) {
            recomp_input_host_bind(requestBinding(request), device == RECOMP_REBIND_ALL, source);
            changed = true;
        } else if (recomp_input_host_pad_id(device - 1u, id) &&
                   recomp_input_host_pad_bind(requestBinding(request), id, source)) {
            changed = true;
        }
    }
    if (source >= 0 || other >= 0) {
        listening = 0;
        settling = true;
    }
}

// One set's entries, each as `indent` key: name, from the source of each binding.
template <typename Source> std::string setEntries(const char *indent, bool pad, Source source)
{
    std::string out;
    for (unsigned binding = 0u; binding < RECOMP_INPUT_BIND_COUNT; ++binding) {
        const char *name = recomp_input_host_source_name(pad, source(binding));
        out += std::string(binding == 0u ? "\n" : ",\n") + indent + "\"" + recomp_input_host_binding_name(binding) +
            "\": \"" + (name != nullptr ? name : "") + "\"";
    }
    return out;
}

bool save(const char *variable, bool pad)
{
    const char *path = std::getenv(variable);
    if (path == nullptr || *path == '\0') {
        std::fprintf(stderr, "recomp rebind: %s is not set; the change lasts until the game closes\n", variable);
        return true;
    }
    std::string out = "{" + setEntries("  ", pad, [pad](unsigned binding) { return recomp_input_host_bound(binding, pad); });
    for (unsigned menu = 0u; !pad && menu < RECOMP_INPUT_MENU_COUNT; ++menu) {
        const char *name = recomp_input_host_source_name(false, recomp_input_host_menu_key(menu));
        out += std::string(",\n  \"") + recomp_input_host_menu_name(menu) + "\": \"" + (name != nullptr ? name : "") + "\"";
    }
    char id[RECOMP_INPUT_PAD_ID_MAX];
    for (unsigned set = 0u; pad && recomp_input_host_pad_set_id(set, id); ++set) {
        out += std::string(set == 0u ? ",\n  \"controllers\": {\n" : ",\n") + "    \"" + id + "\": {" +
            setEntries("      ", true, [&id](unsigned binding) { return recomp_input_host_pad_bound(binding, id); }) + "\n    }";
    }
    if (pad && recomp_input_host_pad_set_id(0u, id)) out += "\n  }";
    out += "\n}\n";
    if (recomp_settings_write(path, out)) return true;
    std::fprintf(stderr, "recomp rebind: cannot save %s\n", path);
    return false;
}

const char *const CONTROLLERS = "controllers";

// Each given button's source, from a file's entries; the controller file's
// "controllers" key is not a button.
void parseSet(const char *path, const RecompSettingsEntries &entries, bool pad, int sources[RECOMP_INPUT_BIND_COUNT],
    bool given[RECOMP_INPUT_BIND_COUNT])
{
    for (const auto &[key, value] : entries) {
        if (pad && key == CONTROLLERS) continue;
        if (!pad && (key == recomp_input_host_menu_name(RECOMP_INPUT_MENU_CONFIRM) ||
                     key == recomp_input_host_menu_name(RECOMP_INPUT_MENU_CANCEL)))
            continue;
        unsigned binding = 0u;
        while (binding < RECOMP_INPUT_BIND_COUNT && key != recomp_input_host_binding_name(binding)) ++binding;
        const bool unbound = value == "\"\"";
        std::string name;
        const int source = !unbound && recomp_settings_string(value, &name)
            ? recomp_input_host_source(pad, name.c_str()) : -1;
        if (binding == RECOMP_INPUT_BIND_COUNT || (!unbound && source < 0)) {
            std::fprintf(stderr, "recomp rebind: %s: cannot bind %s to %s\n", path, key.c_str(), value.c_str());
            continue;
        }
        sources[binding] = source;
        given[binding] = true;
    }
}

// The controller file's models: each identity's own object of buttons.
void loadControllers(const char *path, const std::string &value)
{
    RecompSettingsEntries models;
    if (!recomp_settings_parse(value, &models)) {
        std::fprintf(stderr, "recomp rebind: %s: \"%s\" is not an object of controllers; skipped\n", path, CONTROLLERS);
        return;
    }
    for (const auto &[id, set] : models) {
        RecompSettingsEntries buttons;
        int sources[RECOMP_INPUT_BIND_COUNT] = {};
        bool given[RECOMP_INPUT_BIND_COUNT] = {};
        if (!recomp_settings_parse(set, &buttons)) {
            std::fprintf(stderr, "recomp rebind: %s: controller %s is not an object; skipped\n", path, id.c_str());
            continue;
        }
        parseSet(path, buttons, true, sources, given);
        if (!recomp_input_host_pad_load(id.c_str(), sources, given))
            std::fprintf(stderr, "recomp rebind: %s: cannot keep a set for controller %s\n", path, id.c_str());
    }
}

// The keyboard's menu keys; one the file leaves out takes the key it gives A or B.
void loadMenuKeys(const char *path, const RecompSettingsEntries &entries)
{
    static const unsigned STANDS_FOR[RECOMP_INPUT_MENU_COUNT] = {RECOMP_INPUT_BIND_A, RECOMP_INPUT_BIND_B};
    const auto find = [&entries](const char *name) {
        auto entry = entries.begin();
        while (entry != entries.end() && entry->first != name) ++entry;
        return entry;
    };
    for (unsigned menu = 0u; menu < RECOMP_INPUT_MENU_COUNT; ++menu) {
        const auto own = find(recomp_input_host_menu_name(menu));
        if (own == entries.end()) {
            if (find(recomp_input_host_binding_name(STANDS_FOR[menu])) != entries.end())
                recomp_input_host_bind_menu_key(menu, recomp_input_host_bound(STANDS_FOR[menu], false));
            continue;
        }
        std::string name;
        const int key = recomp_settings_string(own->second, &name) ? recomp_input_host_source(false, name.c_str()) : -1;
        if (key >= 0) recomp_input_host_bind_menu_key(menu, key);
        else std::fprintf(stderr, "recomp rebind: %s: cannot bind %s to %s\n", path, own->first.c_str(), own->second.c_str());
    }
}

void load(const char *variable, bool pad)
{
    const char *path = std::getenv(variable);
    std::string content;
    if (path == nullptr || *path == '\0' || !recomp_settings_read(path, &content)) return; // the defaults
    RecompSettingsEntries entries;
    if (!recomp_settings_parse(content, &entries)) {
        std::fprintf(stderr, "recomp rebind: %s is not a JSON object; the defaults stay\n", path);
        return;
    }
    int sources[RECOMP_INPUT_BIND_COUNT] = {};
    bool given[RECOMP_INPUT_BIND_COUNT] = {};
    parseSet(path, entries, pad, sources, given);
    recomp_input_host_load_bindings(pad, sources, given);
    for (const auto &[key, value] : entries)
        if (pad && key == CONTROLLERS) loadControllers(path, value);
    if (!pad) loadMenuKeys(path, entries);
}

} // namespace

void recomp_rebind_load(void)
{
    load("RECOMP_KEYBOARD_SETTINGS", false);
    load("RECOMP_CONTROLLER_SETTINGS", true);
}

void recomp_rebind_listen(unsigned binding, unsigned device)
{
    if (binding >= RECOMP_REBIND_MENU + (device == 0u ? RECOMP_INPUT_MENU_COUNT : 0u) || device > RECOMP_REBIND_ALL) return;
    armed = false;
    listening = makeRequest(binding, device);
}

bool recomp_rebind_listening(void) { return listening != 0; }

void recomp_rebind_reset(unsigned device) { if (device <= RECOMP_REBIND_ALL) resetting = makeRequest(0u, device); }

const char *recomp_rebind_name(unsigned binding, unsigned device)
{
    char id[RECOMP_INPUT_PAD_ID_MAX];
    if (binding >= RECOMP_REBIND_MENU)
        return device == 0u ? recomp_input_host_source_name(false, recomp_input_host_menu_key(binding - RECOMP_REBIND_MENU)) : nullptr;
    if (device == 0u || device == RECOMP_REBIND_ALL)
        return recomp_input_host_source_name(device == RECOMP_REBIND_ALL, recomp_input_host_bound(binding, device == RECOMP_REBIND_ALL));
    if (device > RECOMP_INPUT_PORT_COUNT || !recomp_input_host_pad_id(device - 1u, id)) return nullptr;
    return recomp_input_host_source_name(true, recomp_input_host_pad_bound(binding, id));
}

const char *recomp_rebind_label(unsigned binding, unsigned device)
{
    char id[RECOMP_INPUT_PAD_ID_MAX];
    if (binding >= RECOMP_REBIND_MENU) return recomp_rebind_name(binding, device);
    if (device == 0u || device == RECOMP_REBIND_ALL)
        return recomp_input_host_source_label(device == RECOMP_REBIND_ALL,
            recomp_input_host_bound(binding, device == RECOMP_REBIND_ALL));
    if (device > RECOMP_INPUT_PORT_COUNT || !recomp_input_host_pad_id(device - 1u, id)) return nullptr;
    return recomp_input_host_port_source_label(device - 1u, recomp_input_host_pad_bound(binding, id));
}

void recomp_rebind_save(void)
{
    if (!changed.exchange(false)) return;
    const bool keyboard = save("RECOMP_KEYBOARD_SETTINGS", false);
    const bool controller = save("RECOMP_CONTROLLER_SETTINGS", true);
    if (!keyboard || !controller) changed = true; // retry at the next save, keeping changes made meanwhile
}

void recomp_rebind_filter(uint32_t port, RecompInputGamepad *pad)
{
    if (port >= RECOMP_INPUT_PORT_COUNT) return;
    if (const int reset = resetting.exchange(0); reset != 0) {
        const unsigned device = requestDevice(reset);
        char id[RECOMP_INPUT_PAD_ID_MAX];
        if (device == 0u || device == RECOMP_REBIND_ALL) {
            for (unsigned binding = 0u; binding < RECOMP_INPUT_BIND_COUNT; ++binding)
                recomp_input_host_bind(binding, device == RECOMP_REBIND_ALL, -1);
            for (unsigned menu = 0u; device == 0u && menu < RECOMP_INPUT_MENU_COUNT; ++menu)
                recomp_input_host_bind_menu_key(menu, -1);
            changed = true;
        } else if (recomp_input_host_pad_id(device - 1u, id)) {
            recomp_input_host_pad_reset(id);
            changed = true;
        }
    }
    held[port] = anyHeld(*pad);
    const int request = listening;
    if (request != 0 && port == 0u) listen(request);
    if (settling) {
        bool down = false;
        for (const bool h : held) down = down || h;
        settling = down;
    }
    if (request != 0 || settling) *pad = RecompInputGamepad{};
}

void recomp_rebind_release(uint32_t port)
{
    if (port < RECOMP_INPUT_PORT_COUNT) held[port] = false;
}
