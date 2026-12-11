#include "keyboard_bindings.h"
#include <cstdio>

namespace DarkRecomp::Native {
const std::array<KeyboardActionInfo, kKeyboardActionCount>& keyboardActions() noexcept {
    static constexpr std::array<KeyboardActionInfo, kKeyboardActionCount> actions{{
        {L"MOVE FORWARD", L"MoveForward"}, {L"MOVE BACKWARD", L"MoveBackward"},
        {L"MOVE LEFT", L"MoveLeft"}, {L"MOVE RIGHT", L"MoveRight"},
        {L"LOOK UP", L"LookUp"}, {L"LOOK DOWN", L"LookDown"},
        {L"LOOK LEFT", L"LookLeft"}, {L"LOOK RIGHT", L"LookRight"},
        {L"JUMP", L"Jump"}, {L"USE / CONFIRM", L"Use"}, {L"RELOAD", L"Reload"},
        {L"CROUCH", L"Crouch"}, {L"ZOOM", L"Zoom"},
        {L"FIRE RIGHT WEAPON", L"FireRight"}, {L"FIRE LEFT WEAPON", L"FireLeft"},
        {L"PREVIOUS WEAPON", L"PreviousWeapon"}, {L"NEXT WEAPON", L"NextWeapon"},
        {L"PREVIOUS DARKNESS POWER", L"PreviousPower"}, {L"NEXT DARKNESS POWER", L"NextPower"},
        {L"MANIFEST DARKNESS", L"ManifestDarkness"}, {L"USE DARKNESS POWER", L"UseDarkness"},
        {L"REDIRECT DARKLING", L"RedirectDarkling"}, {L"JOURNAL", L"Journal"}, {L"PAUSE", L"Pause"},
        {L"PREVIOUS DIALOGUE CHOICE", L"PreviousDialogueChoice"},
        {L"NEXT DIALOGUE CHOICE", L"NextDialogueChoice"},
        {L"WALK (ALTERNATE)", L"Walk"}, {L"POWER RING", L"PowerRing"}
    }};
    return actions;
}
KeyboardBindings defaultKeyboardBindings() noexcept {
    KeyboardBindings result;
    constexpr std::array<uint16_t, kKeyboardActionCount> primary{
        'W','S','A','D','I','K','J','L', VK_SPACE,'E','R',VK_CONTROL,VK_SHIFT,
        'X','Z','1','2','3','4','Q','G','F',VK_TAB,VK_RETURN,'3','4',VK_MENU};
    for (size_t i = 0; i < primary.size(); ++i) result.keys[i][0] = primary[i];
#ifdef _WIN32
    result.keys[size_t(KeyboardAction::PowerRing)][0] = 'V';
#endif
    result.keys[size_t(KeyboardAction::Crouch)][1] = 'C';
    result.keys[size_t(KeyboardAction::FireRight)][1] = VK_LBUTTON;
    result.keys[size_t(KeyboardAction::FireLeft)][1] = VK_RBUTTON;
    result.keys[size_t(KeyboardAction::Zoom)][1] = VK_MBUTTON;
    result.keys[size_t(KeyboardAction::PreviousWeapon)][1] = kMouseWheelDown;
    result.keys[size_t(KeyboardAction::NextWeapon)][1] = kMouseWheelUp;
    result.keys[size_t(KeyboardAction::PreviousDialogueChoice)][1] = kMouseWheelUp;
    result.keys[size_t(KeyboardAction::NextDialogueChoice)][1] = kMouseWheelDown;
    return result;
}
bool isMouseBindingKey(unsigned key) noexcept {
    return key == VK_LBUTTON || key == VK_RBUTTON || key == VK_MBUTTON ||
           key == VK_XBUTTON1 || key == VK_XBUTTON2 || isWheelBindingKey(key);
}
bool isWheelBindingKey(unsigned key) noexcept {
    return key == kMouseWheelUp || key == kMouseWheelDown;
}
bool assignableKeyboardKey(unsigned key) noexcept {
    if (!key) return true; // Explicitly unbound.
    if (isMouseBindingKey(key)) return true;
    if (key >= '0' && key <= '9') return true;
    if (key >= 'A' && key <= 'Z') return true;
    if (key >= VK_NUMPAD0 && key <= VK_DIVIDE) return true;
    if (key >= VK_F1 && key <= VK_F24)
        return key != VK_F1 && key != VK_F2 && key != VK_F5 && key != VK_F6 && key != VK_F8;
    switch (key) {
    case VK_BACK: case VK_TAB: case VK_RETURN: case VK_SHIFT: case VK_CONTROL: case VK_MENU:
    case VK_SPACE: case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
    case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN: case VK_INSERT: case VK_DELETE:
    case VK_OEM_1: case VK_OEM_PLUS: case VK_OEM_COMMA: case VK_OEM_MINUS:
    case VK_OEM_PERIOD: case VK_OEM_2: case VK_OEM_3: case VK_OEM_4:
    case VK_OEM_5: case VK_OEM_6: case VK_OEM_7: case VK_OEM_102:
        return true;
    default: return false;
    }
}
bool validKeyboardBindings(const KeyboardBindings& bindings) noexcept {
    std::array<std::array<bool, kBindingKeyCount>, 3> used{};
    for (size_t action = 0; action < bindings.keys.size(); ++action) {
        auto& context = used[keyboardBindingContext(KeyboardAction(action))];
        for (const auto key : bindings.keys[action]) {
            if (!assignableKeyboardKey(key) || (key && context[key]) ||
                (KeyboardAction(action) == KeyboardAction::PowerRing && isWheelBindingKey(key))) return false;
            if (key) context[key] = true;
        }
    }
    return true;
}
bool assignKeyboardKey(KeyboardBindings& bindings, KeyboardAction action, size_t slot, unsigned key) noexcept {
    const auto index = size_t(action);
    if (index >= bindings.keys.size() || slot >= kKeyboardBindingSlots || !assignableKeyboardKey(key) ||
        !validKeyboardBindings(bindings)) return false;
    auto& current = bindings.keys[index][slot];
    if (action == KeyboardAction::PowerRing && isWheelBindingKey(key)) return false;
    if (key == current) return true;
    if (key) for (size_t other = 0; other < bindings.keys.size(); ++other) {
        if (keyboardBindingContext(KeyboardAction(other)) != keyboardBindingContext(action)) continue;
        for (auto& assigned : bindings.keys[other])
            if (assigned == key) {
                if (KeyboardAction(other) == KeyboardAction::PowerRing && isWheelBindingKey(current)) return false;
                assigned = current; current = uint16_t(key); return true;
            }
    }
    current = uint16_t(key);
    return true;
}
std::wstring keyboardKeyName(unsigned key) {
    if (!key) return L"UNBOUND";
    switch (key) {
    case VK_LBUTTON: return L"MOUSE LEFT";
    case VK_RBUTTON: return L"MOUSE RIGHT";
    case VK_MBUTTON: return L"MOUSE MIDDLE";
    case VK_XBUTTON1: return L"MOUSE 4";
    case VK_XBUTTON2: return L"MOUSE 5";
    case kMouseWheelUp: return L"WHEEL UP";
    case kMouseWheelDown: return L"WHEEL DOWN";
    default: break;
    }
    if (key == VK_CONTROL) return L"CTRL";
    if (key == VK_SHIFT) return L"SHIFT";
    if (key == VK_MENU) return L"ALT";
    UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    switch (key) {
    case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME: case VK_LEFT: case VK_UP:
    case VK_RIGHT: case VK_DOWN: case VK_INSERT: case VK_DELETE: case VK_DIVIDE:
        scan |= 0x100; break;
    }
    wchar_t name[64]{};
    if (scan) {
        const int length = GetKeyNameTextW(LONG(scan << 16), name, 64);
        if (length) { CharUpperBuffW(name, DWORD(length)); return name; }
    }
    return L"KEY " + std::to_wstring(key);
}
std::string keyboardKeyPrompt(unsigned key) {
    if (!key) return "-";
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::string(1, char(key));
    if (key >= VK_F1 && key <= VK_F24) return "F" + std::to_string(key - VK_F1 + 1);
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) return "N" + std::to_string(key - VK_NUMPAD0);
    switch (key) {
    case VK_LBUTTON: return "LMB"; case VK_RBUTTON: return "RMB"; case VK_MBUTTON: return "MMB";
    case VK_XBUTTON1: return "M4"; case VK_XBUTTON2: return "M5";
    case kMouseWheelUp: return "WhUp"; case kMouseWheelDown: return "WhDn";
    case VK_SPACE: return "Spc"; case VK_RETURN: return "Ent"; case VK_TAB: return "Tab";
    case VK_CONTROL: return "Ct"; case VK_SHIFT: return "Sh"; case VK_MENU: return "Alt"; case VK_BACK: return "Bk";
    case VK_LEFT: return "<"; case VK_RIGHT: return ">"; case VK_UP: return "^"; case VK_DOWN: return "v";
    case VK_HOME: return "Home"; case VK_END: return "End"; case VK_PRIOR: return "PgUp";
    case VK_NEXT: return "PgDn"; case VK_INSERT: return "Ins"; case VK_DELETE: return "Del";
    case VK_ADD: case VK_OEM_PLUS: return "+"; case VK_SUBTRACT: case VK_OEM_MINUS: return "-";
    case VK_MULTIPLY: return "*"; case VK_DIVIDE: return "Div"; case VK_OEM_2: return "Slash";
    case VK_DECIMAL: case VK_OEM_PERIOD: return "."; case VK_OEM_COMMA: return ",";
    case VK_OEM_1: return ";"; case VK_OEM_3: return "`"; case VK_OEM_4: return "[";
    case VK_OEM_5: case VK_OEM_102: return "\\"; case VK_OEM_6: return "]"; case VK_OEM_7: return "'";
    default: return "?";
    }
}
}
