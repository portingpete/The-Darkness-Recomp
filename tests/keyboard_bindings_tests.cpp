#include "app/windows/keyboard_settings.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <utility>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
namespace {
void check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }
std::string bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}
int main() {
    const auto path = std::filesystem::temp_directory_path() /
        (L"DarkRecomp-keyboard-test-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
    struct Cleanup {
        std::filesystem::path path; bool owned = false;
        ~Cleanup() { if (owned) { std::error_code error; std::filesystem::remove(path, error); } }
    } cleanup{path};
    try {
        check(!std::filesystem::exists(path), "isolated fixture already exists");
        cleanup.owned = true;
        const auto defaults = defaultKeyboardBindings();
        check(validKeyboardBindings(defaults) && loadKeyboardBindings(path) == defaults, "default selection invalid");
        check(defaults.keys[size_t(KeyboardAction::Crouch)] == std::array<uint16_t, 2>{VK_CONTROL, 'C'},
              "default crouch alternatives lost");
        check(defaults.keys[size_t(KeyboardAction::FireRight)] == std::array<uint16_t, 2>{'X', VK_LBUTTON} &&
              defaults.keys[size_t(KeyboardAction::FireLeft)] == std::array<uint16_t, 2>{'Z', VK_RBUTTON} &&
              defaults.keys[size_t(KeyboardAction::Zoom)] == std::array<uint16_t, 2>{VK_SHIFT, VK_MBUTTON},
              "default mouse alternatives lost");
        check(defaults.keys[size_t(KeyboardAction::PreviousWeapon)][1] == kMouseWheelDown &&
              defaults.keys[size_t(KeyboardAction::NextWeapon)][1] == kMouseWheelUp,
              "default wheel weapon controls lost");
        check(defaults.keys[size_t(KeyboardAction::PreviousDialogueChoice)] == std::array<uint16_t, 2>{'3', kMouseWheelUp} &&
              defaults.keys[size_t(KeyboardAction::NextDialogueChoice)] == std::array<uint16_t, 2>{'4', kMouseWheelDown},
              "independent dialogue defaults lost");
        auto scoped = defaults;
        check(defaults.keys[size_t(KeyboardAction::Walk)][0] == VK_MENU &&
              assignKeyboardKey(scoped, KeyboardAction::Walk, 0, 'W') &&
              scoped.keys[size_t(KeyboardAction::MoveForward)][0] == 'W' && validKeyboardBindings(scoped),
              "movement modifiers must remap independently without displacing gameplay keys");
        scoped = defaults;
        check(assignKeyboardKey(scoped, KeyboardAction::PreviousDialogueChoice, 0, '1') &&
              scoped.keys[size_t(KeyboardAction::PreviousWeapon)] == defaults.keys[size_t(KeyboardAction::PreviousWeapon)] &&
              scoped.keys[size_t(KeyboardAction::NextWeapon)] == defaults.keys[size_t(KeyboardAction::NextWeapon)],
              "dialogue assignment displaced a gameplay binding");
        check(assignKeyboardKey(scoped, KeyboardAction::NextDialogueChoice, 0, '1') &&
              scoped.keys[size_t(KeyboardAction::PreviousDialogueChoice)][0] == '4' &&
              scoped.keys[size_t(KeyboardAction::PreviousWeapon)][0] == '1' && validKeyboardBindings(scoped),
              "dialogue conflict did not swap within its own context");
        scoped.keys[size_t(KeyboardAction::NextDialogueChoice)][1] = kMouseWheelUp;
        check(!validKeyboardBindings(scoped), "duplicate dialogue keys were accepted within one context");
        const std::array<std::pair<unsigned, const char*>, 7> mouseKeys{{
            {VK_LBUTTON, "LMB"}, {VK_RBUTTON, "RMB"}, {VK_MBUTTON, "MMB"},
            {VK_XBUTTON1, "M4"}, {VK_XBUTTON2, "M5"},
            {kMouseWheelUp, "WhUp"}, {kMouseWheelDown, "WhDn"}
        }};
        for (const auto [key, prompt] : mouseKeys) {
            auto mouseBinding = defaults;
            check(assignKeyboardKey(mouseBinding, KeyboardAction::Jump, 0, key) &&
                  mouseBinding.keys[size_t(KeyboardAction::Jump)][0] == key &&
                  validKeyboardBindings(mouseBinding), "mouse button assignment rejected");
            check(!keyboardKeyName(key).empty() && keyboardKeyPrompt(key) == prompt,
                  "mouse button label unavailable");
        }
        auto mouseConflict = defaults;
        check(assignKeyboardKey(mouseConflict, KeyboardAction::Jump, 0, VK_LBUTTON) &&
              mouseConflict.keys[size_t(KeyboardAction::FireRight)][1] == VK_SPACE,
              "duplicate mouse button did not swap the displaced binding");
        auto selected = defaults;
        check(assignKeyboardKey(selected, KeyboardAction::MoveForward, 0, VK_UP), "arrow movement assignment rejected");
        check(assignKeyboardKey(selected, KeyboardAction::Jump, 0, 'E') &&
              selected.keys[size_t(KeyboardAction::Use)][0] == VK_SPACE &&
              selected.keys[size_t(KeyboardAction::Jump)][0] == 'E', "duplicate action did not swap assignments");
        check(assignKeyboardKey(selected, KeyboardAction::Reload, 1, VK_OEM_1), "punctuation assignment rejected");
        check(assignKeyboardKey(selected, KeyboardAction::Crouch, 1, 0), "unbinding secondary rejected");
        check(assignKeyboardKey(selected, KeyboardAction::Crouch, 1, VK_MENU) &&
              keyboardKeyName(VK_MENU) == L"ALT" && keyboardKeyPrompt(VK_MENU) == "Alt",
              "Alt assignment or labels rejected");
        check(assignKeyboardKey(selected, KeyboardAction::Use, 1, VK_LBUTTON) &&
              assignKeyboardKey(selected, KeyboardAction::LookUp, 1, VK_XBUTTON1) &&
              assignKeyboardKey(selected, KeyboardAction::LookDown, 1, VK_XBUTTON2) &&
              assignKeyboardKey(selected, KeyboardAction::PreviousPower, 0, kMouseWheelUp) &&
              assignKeyboardKey(selected, KeyboardAction::NextPower, 1, kMouseWheelDown),
              "mouse persistence selection rejected");
        check(assignKeyboardKey(selected, KeyboardAction::PreviousDialogueChoice, 0, 'H') &&
              assignKeyboardKey(selected, KeyboardAction::NextDialogueChoice, 0, 'N') &&
              assignKeyboardKey(selected, KeyboardAction::PreviousDialogueChoice, 1, 0) &&
              assignKeyboardKey(selected, KeyboardAction::NextDialogueChoice, 1, VK_XBUTTON1) &&
              selected.keys[size_t(KeyboardAction::LookUp)][1] == VK_XBUTTON1,
              "separate dialogue binding selection changed gameplay bindings");
        for (const auto key : std::array<unsigned, 10>{VK_ESCAPE,VK_F1,VK_F2,VK_F5,VK_F6,VK_F8,VK_LWIN,VK_RWIN,258,65535}) {
            const auto before = selected;
            check(!assignKeyboardKey(selected, KeyboardAction::Jump, 0, unsigned(key)) && selected == before,
                  "reserved key assignment changed controls");
        }
        check(!assignKeyboardKey(selected, KeyboardAction::Count, 0, 'P') &&
              !assignKeyboardKey(selected, KeyboardAction::Jump, 2, 'P'), "invalid action or slot accepted");
        check(WritePrivateProfileStringW(L"Display", L"FieldOfView", L"93.125", path.wstring().c_str()) &&
              WritePrivateProfileStringW(L"Other", L"Preserve", L"yes", path.wstring().c_str()), "cannot seed unrelated settings");
        check(saveKeyboardBindings(path, selected) && loadKeyboardBindings(path) == selected, "keyboard round trip failed");
        check(GetPrivateProfileIntW(L"Keyboard", L"BindingsVersion", 0, path.wstring().c_str()) == 3,
              "saved bindings did not mark wheel-aware configuration");
        wchar_t text[32]{};
        GetPrivateProfileStringW(L"Display", L"FieldOfView", L"", text, 32, path.wstring().c_str());
        check(std::wstring_view(text) == L"93.125", "keyboard save changed display setting");
        GetPrivateProfileStringW(L"Other", L"Preserve", L"", text, 32, path.wstring().c_str());
        check(std::wstring_view(text) == L"yes", "keyboard save changed unrelated section");
        const auto saved = bytes(path);
        auto invalid = selected; invalid.keys[size_t(KeyboardAction::Reload)][0] = VK_ESCAPE;
        check(!saveKeyboardBindings(path, invalid) && bytes(path) == saved, "invalid save changed file");
#if defined(__APPLE__)
        // POSIX readers retain the original inode across atomic replacement.
        // Verify both that open readers see their complete snapshot and that
        // new readers see the newly committed configuration.
        std::ifstream reader(path, std::ios::binary);
        check(reader.is_open(), "cannot open isolated settings snapshot");
        check(saveKeyboardBindings(path, defaults) && loadKeyboardBindings(path) == defaults,
              "atomic replacement failed while a reader was open");
        const std::string snapshot{std::istreambuf_iterator<char>(reader), std::istreambuf_iterator<char>()};
        check(snapshot == saved, "atomic replacement changed an existing reader's snapshot");
#else
        const HANDLE locked = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(locked != INVALID_HANDLE_VALUE, "cannot lock isolated fixture");
        const bool lockWrite = saveKeyboardBindings(path, defaults);
        CloseHandle(locked);
        check(!lockWrite && bytes(path) == saved && loadKeyboardBindings(path) == selected,
              "failed final replacement partially changed controls");
#endif
        check(saveKeyboardBindings(path, defaults), "cannot restore defaults");
        for (const auto malformed : {L"-1", L"258", L"65535", L"1oops", L"42949672960", L"27"}) {
            WritePrivateProfileStringW(L"Keyboard", L"MoveForwardPrimary", malformed, path.wstring().c_str());
            check(loadKeyboardBindings(path) == defaults, "malformed saved key did not recover");
        }
        WritePrivateProfileStringW(L"Keyboard", L"MoveForwardPrimary", L"69", path.wstring().c_str());
        check(loadKeyboardBindings(path) == defaults, "duplicate saved key did not recover complete defaults");
        WritePrivateProfileStringW(L"Keyboard", L"MoveForwardPrimary", L"0", path.wstring().c_str());
        auto unbound = defaults; unbound.keys[size_t(KeyboardAction::MoveForward)][0] = 0;
        check(loadKeyboardBindings(path) == unbound, "explicit unbound key treated as missing");
        check(!keyboardKeyName(VK_UP).empty() && keyboardKeyPrompt('P') == "P" && keyboardKeyPrompt(VK_CONTROL) == "Ct",
              "key labels unavailable");
        auto legacy = defaults;
        legacy.keys[size_t(KeyboardAction::FireRight)][1] = 0;
        legacy.keys[size_t(KeyboardAction::FireLeft)][1] = 0;
        legacy.keys[size_t(KeyboardAction::Zoom)][1] = 0;
        check(saveKeyboardBindings(path, legacy) && loadKeyboardBindings(path) == legacy,
              "versioned explicit mouse unbinding was restored");
        check(WritePrivateProfileStringW(L"Keyboard", L"BindingsVersion", nullptr, path.wstring().c_str()) &&
              loadKeyboardBindings(path) == defaults, "legacy mouse controls were not restored");
        auto legacyCustom = legacy;
        check(assignKeyboardKey(legacyCustom, KeyboardAction::FireRight, 0, 'P') &&
              assignKeyboardKey(legacyCustom, KeyboardAction::FireRight, 1, 'O') &&
              assignKeyboardKey(legacyCustom, KeyboardAction::FireLeft, 0, 0) &&
              assignKeyboardKey(legacyCustom, KeyboardAction::FireLeft, 1, 'Z') &&
              saveKeyboardBindings(path, legacyCustom) &&
              WritePrivateProfileStringW(L"Keyboard", L"BindingsVersion", nullptr, path.wstring().c_str()),
              "cannot prepare legacy custom controls");
        auto migratedCustom = legacyCustom;
        migratedCustom.keys[size_t(KeyboardAction::FireLeft)][0] = VK_RBUTTON;
        migratedCustom.keys[size_t(KeyboardAction::Zoom)][1] = VK_MBUTTON;
        check(loadKeyboardBindings(path) == migratedCustom,
              "legacy migration displaced custom keys or missed the primary vacancy");
        auto legacyReassigned = legacy;
        check(assignKeyboardKey(legacyReassigned, KeyboardAction::Use, 1, VK_LBUTTON) &&
              saveKeyboardBindings(path, legacyReassigned) &&
              WritePrivateProfileStringW(L"Keyboard", L"BindingsVersion", nullptr, path.wstring().c_str()),
              "cannot prepare explicitly reassigned legacy mouse fixture");
        auto migratedReassigned = legacyReassigned;
        migratedReassigned.keys[size_t(KeyboardAction::FireLeft)][1] = VK_RBUTTON;
        migratedReassigned.keys[size_t(KeyboardAction::Zoom)][1] = VK_MBUTTON;
        check(loadKeyboardBindings(path) == migratedReassigned,
              "legacy migration duplicated an explicitly reassigned mouse button");
        auto noWheel = defaults;
        noWheel.keys[size_t(KeyboardAction::PreviousWeapon)][1] = 0;
        noWheel.keys[size_t(KeyboardAction::NextWeapon)][1] = 0;
        check(saveKeyboardBindings(path, noWheel) && loadKeyboardBindings(path) == noWheel,
              "explicit wheel unbinding was restored");
        check(WritePrivateProfileStringW(L"Keyboard", L"BindingsVersion", L"2", path.wstring().c_str()) &&
              loadKeyboardBindings(path) == defaults, "version 2 fixed wheel controls were not migrated");
        auto customWheel = noWheel;
        check(assignKeyboardKey(customWheel, KeyboardAction::PreviousWeapon, 0, 'P') &&
              assignKeyboardKey(customWheel, KeyboardAction::PreviousWeapon, 1, 'O') &&
              assignKeyboardKey(customWheel, KeyboardAction::NextWeapon, 0, 0) &&
              assignKeyboardKey(customWheel, KeyboardAction::NextWeapon, 1, 'N') &&
              saveKeyboardBindings(path, customWheel) &&
              WritePrivateProfileStringW(L"Keyboard", L"BindingsVersion", L"2", path.wstring().c_str()),
              "cannot seed custom version 2 wheel migration");
        auto migratedWheel = customWheel;
        migratedWheel.keys[size_t(KeyboardAction::NextWeapon)][0] = kMouseWheelUp;
        check(loadKeyboardBindings(path) == migratedWheel,
              "wheel migration displaced custom keys or missed the primary vacancy");
        check(saveKeyboardBindings(path, selected), "cannot seed old settings dialogue migration");
        for (const auto name : {L"PreviousDialogueChoicePrimary", L"PreviousDialogueChoiceSecondary",
                               L"NextDialogueChoicePrimary", L"NextDialogueChoiceSecondary"})
            check(WritePrivateProfileStringW(L"Keyboard", name, nullptr, path.wstring().c_str()) != FALSE,
                  "cannot remove new dialogue fields from an old settings fixture");
        auto oldSettings = selected;
        oldSettings.keys[size_t(KeyboardAction::PreviousDialogueChoice)] = defaults.keys[size_t(KeyboardAction::PreviousDialogueChoice)];
        oldSettings.keys[size_t(KeyboardAction::NextDialogueChoice)] = defaults.keys[size_t(KeyboardAction::NextDialogueChoice)];
        check(loadKeyboardBindings(path) == oldSettings,
              "old settings did not add dialogue defaults without changing custom gameplay controls");
        auto customV = defaults;
        customV.keys[size_t(KeyboardAction::Use)][0] = 'V';
        customV.keys[size_t(KeyboardAction::PowerRing)][0] = 0;
        check(saveKeyboardBindings(path, customV) &&
              WritePrivateProfileStringW(L"Keyboard", L"PowerRingPrimary", nullptr, path.wstring().c_str()) &&
              loadKeyboardBindings(path) == customV, "older custom V binding was displaced");
        check(!assignKeyboardKey(customV, KeyboardAction::PowerRing, 0, kMouseWheelDown) &&
              assignKeyboardKey(customV, KeyboardAction::PowerRing, 0, VK_XBUTTON1),
              "ring requires a button that can be held");
        std::puts("Keyboard bindings: keyboard/mouse controls, conflict swaps, atomic persistence and legacy migration passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Keyboard bindings: %s\n", error.what()); return 1;
    }
}
