#pragma once
#include "runtime/native/graphics_settings.h"
#include "runtime/native/video_settings_menu.h"
#include "runtime/native/fov_settings.h"
#include "runtime/native/draw_distance.h"
#include "runtime/native/language_settings.h"
#include "runtime/native/native_menu_text.h"
#include "runtime/native/input.h"
#include "runtime/native/movement_settings.h"
#include <bit>
#include <cstring>
#include <fstream>
#include <utility>

// Read through the guest's real file imports, including the startup archive.
// A correct loose registry alone cannot affect the prefetched pause menu.
static void testVideoMenuFiles(PPCContext& ctx) {
    auto* base = memory->base();
    const auto& assets = memory->nativeMenuAssets();
    const auto menu = assets.menu.empty() ? memory->gameDirectory() / "Content/Gui/CubeWnd.xcr" : assets.menu;
    const auto archive = assets.archive.empty()
        ? memory->gameDirectory() / "Content/Xdf/GameContext_Create.XDF" : assets.archive;
    for (const auto& pair : {std::pair{"game:\\Content\\Gui\\CubeWnd.xcr", menu},
                             std::pair{"D:\\Content\\Xdf\\GameContext_Create.XDF", archive}}) {
        std::ifstream input(pair.second, std::ios::binary);
        const std::vector<char> expected{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        check(!expected.empty(), "packaged menu dependency missing");
        const auto scratch = memory->allocate(uint32_t(expected.size()) + 4096);
        check(scratch != 0, "menu file fixture allocation failed");
        struct Cleanup { uint32_t address; ~Cleanup() { memory->release(address); } } cleanup{scratch};
        const auto ios = scratch + 64, out = scratch + 80, offset = scratch + 96, data = scratch + 4096;
        memory->write32(scratch, 0xfffffffd);
        memory->write32(scratch + 4, scratch + 16);
        memory->write32(scratch + 8, 0x40);
        const auto length = uint32_t(std::strlen(pair.first));
        memory->write32(scratch + 16, (length << 16) | (length + 1));
        memory->write32(scratch + 20, scratch + 256);
        std::memcpy(base + scratch + 256, pair.first, length + 1);
        auto call = ctx;
        call.r3.u64 = out; call.r4.u64 = GENERIC_READ | SYNCHRONIZE;
        call.r5.u64 = scratch; call.r6.u64 = ios; call.r7.u64 = FILE_SHARE_READ; call.r8.u64 = 0x60;
        __imp__NtOpenFile(call, base);
        check(call.r3.u32 == 0, "guest could not open menu dependency");
        const auto handle = memory->read32(out);
        struct Close { PPCContext ctx; uint8_t* base; uint32_t handle;
            ~Close() { ctx.r3.u64 = handle; __imp__NtClose(ctx, base); } } close{ctx, base, handle};
        PPC_STORE_U64(offset, 0);
        call = ctx;
        call.r3.u64 = handle; call.r4.u64 = call.r5.u64 = call.r6.u64 = 0;
        call.r7.u64 = ios; call.r8.u64 = data; call.r9.u64 = expected.size(); call.r10.u64 = offset;
        __imp__NtReadFile(call, base);
        check(call.r3.u32 == 0 && memory->read32(ios + 4) == expected.size() &&
              std::memcmp(base + data, expected.data(), expected.size()) == 0,
              "guest read menu bytes from the wrong dump or replacement");
    }
}



// Exercise the original model selector with two lower-detail meshes. Keep
// the camera transform and asset thresholds unchanged for all three runs.
static void testModelLodDistance(PPCContext ctx) {
    auto* base = memory->base();
    const uint32_t model = memory->allocate(2048);
    check(model != 0, "model detail fixture allocation");
    struct Cleanup { uint32_t addr; ~Cleanup() { memory->release(addr); } } cleanup{model};
    std::memset(base + model, 0, 2048);
    const uint32_t thresholds = model + 128, levels = model + 160, meshes = model + 192;
    const uint32_t object = model + 512, view = model + 576, engine = model + 640, index = model + 1088;
    auto writeFloat = [](uint32_t addr, float x) { memory->write32(addr, std::bit_cast<uint32_t>(x)); };
    memory->write32(model + 28, thresholds);
    memory->write32(model + 124, levels);
    memory->write32(levels + 4, 2);
    memory->write32(levels + 24, meshes);
    memory->write32(meshes, model + 256);
    memory->write32(meshes + 4, model + 384);
    writeFloat(thresholds + 4, 150.f);
    writeFloat(thresholds + 8, 300.f);
    for (unsigned i = 0; i < 4; ++i) writeFloat(view + 20 * i, 1.f);
    writeFloat(view + 48, -20.f);
    auto selectMesh = [&](float distance, unsigned expected) {
        writeFloat(object + 48, distance + 20.f);
        memory->write32(index, UINT32_MAX);
        ctx.r3.u64 = model;
        ctx.r4.u64 = object;
        ctx.r5.u64 = view;
        ctx.r6.u64 = engine;
        ctx.r7.u64 = index;
        sub_825B9528(ctx, base);
        const uint32_t selected = expected ? memory->read32(meshes + 4 * (expected - 1)) : model;
        check(ctx.r3.u32 == selected && memory->read32(index) == expected, "unexpected guest model detail");
    };
    for (unsigned factor : {1u, 2u, 4u}) {
        float scale = 1.f;
        extendModelLodScale(scale, factor);
        writeFloat(engine + 376, scale);
        selectMesh(149.f * factor, 0);
        selectMesh(151.f * factor, 1);
        selectMesh(299.f * factor, 1);
        selectMesh(301.f * factor, 2);
    }
}

// Private menu objects exercise original property parsing and input dispatch.
// This does not render, start the game, or use a GPU.
static void testVideoSettings(PPCContext& ctx) {
    testModelLodDistance(ctx);
    testVideoMenuFiles(ctx);
    const bool russian = russianNativeMenus();
    struct RestoreMenuLanguage {
        bool russian;
        ~RestoreMenuLanguage() { initializeNativeMenuText(russian, 1); }
    } restoreMenuLanguage{russian};
    initializeNativeMenuText(false, 1);
    initializeVideoSettingsMenu();
    check(!graphicsSettings().motionBlur, "motion blur must default to Off");
    check(!graphicsSettings().reduceLightFlicker, "light flicker reduction must default to Off");
    check(graphicsSettings().antialiasing == AntialiasingMode::Off, "antialiasing must default to Off");
    check(graphicsSettings().brightnessPercent == 100, "brightness must default to neutral");
    check(graphicsSettings().subtitleScalePercent == 100, "subtitles must default to the original size");
    for (unsigned bits = 0; bits < 16; ++bits) {
        for (const auto name : {"XREngine_Final5", "XREngine_Final4"}) {
            check(graphicsFragmentFlags(name, bits, true) == (bits & 14), "motion blur remained enabled");
            check(graphicsFragmentFlags(name, bits, false) == (bits & 6), "bloom toggle changed exposure or color mapping");
            check(graphicsFragmentFlags(name, bits | 0x100, false) == ((bits & 6) | 0x100), "unrelated flags were lost");
            check(graphicsFragmentFlags(name, bits, true, true) == bits, "motion blur On did not restore the original permutation");
            check(graphicsFragmentFlags(name, bits | 0x100, false, true) == ((bits & 7) | 0x100),
                  "motion blur On changed bloom, exposure or unrelated flags");
        }
        for (const auto name : {"XRShader_MotionMap", "XREngine_RadialBlurInvert", "XREngine_GaussClampedHurt", "XRShader_FP20_NDSP"})
            for (bool blur : {false, true})
                check(graphicsFragmentFlags(name, bits, false, blur) == bits, "unrelated effect was modified");
    }
    for (const GraphicsSettings s : {GraphicsSettings{0,180,false,false,false,false}, GraphicsSettings{1000,720,true,true,true,true},
                                   GraphicsSettings{60,1080,true,false,false,true}, GraphicsSettings{60,1440,false,true,true,false},
                                   GraphicsSettings{1000,2160,true,true,true,true}})
        for (const auto aa : {AntialiasingMode::Off, AntialiasingMode::FXAA, AntialiasingMode::SMAA,
                              AntialiasingMode::MSAA2x, AntialiasingMode::MSAA4x, AntialiasingMode::MSAA8x}) {
            auto selected = s; selected.antialiasing = aa;
            for (unsigned brightness : {50u, 95u, 100u, 200u})
                for (unsigned anisotropy : {1u, 2u, 4u, 8u, 16u})
                    for (unsigned scale : {50u, 73u, 90u, 100u, 137u, 150u, 200u}) {
                        selected.brightnessPercent = brightness;
                        selected.anisotropyLevels = anisotropy;
                        selected.subtitleScalePercent = scale;
                        check(setGraphicsSettings(selected) && graphicsSettings() == selected,
                              "graphics packing boundary corrupted antialiasing, brightness, filtering or subtitle size");
                    }
        }
    for (const auto aspect : {DisplayAspectMode::Auto, DisplayAspectMode::Stretch4x3}) {
        auto selected = graphicsSettings(); selected.aspectMode = aspect;
        check(setGraphicsSettings(selected) && graphicsSettings() == selected,
              "graphics settings packing corrupted display aspect");
    }
    for (const auto [mode, samples] : {std::pair{AntialiasingMode::Off, 1u}, {AntialiasingMode::FXAA, 1u},
                                      {AntialiasingMode::SMAA, 1u}, {AntialiasingMode::MSAA2x, 2u},
                                      {AntialiasingMode::MSAA4x, 4u}, {AntialiasingMode::MSAA8x, 8u}})
        check(antialiasingSampleCount(mode) == samples, "antialiasing mode has the wrong world sample count");
    setGraphicsSettings({1000,720,true,true,true,true});
    auto invalid = graphicsSettings(); invalid.frameRateLimit = 1001;
    check(!setGraphicsSettings(invalid) && graphicsSettings().frameRateLimit == 1000, "invalid cap changed settings");
    invalid = graphicsSettings(); invalid.renderHeight = 179;
    check(!setGraphicsSettings(invalid) && graphicsSettings().renderHeight == 720, "invalid height changed settings");
    invalid.renderHeight = 2161;
    check(!setGraphicsSettings(invalid) && graphicsSettings().renderHeight == 720, "oversized height changed settings");
    for (unsigned brightness : {0u,49u,201u,~0u}) {
        invalid = graphicsSettings(); invalid.brightnessPercent = brightness;
        const auto saved = graphicsSettings();
        check(!setGraphicsSettings(invalid) && graphicsSettings() == saved, "invalid brightness changed settings");
    }
    for (unsigned mode : {6u, 7u, 255u}) {
        invalid = graphicsSettings(); invalid.antialiasing = AntialiasingMode(mode);
        const auto saved = graphicsSettings();
        check(!setGraphicsSettings(invalid) && graphicsSettings() == saved, "invalid antialiasing mode changed settings");
    }
    invalid = graphicsSettings(); invalid.aspectMode = DisplayAspectMode(2);
    { const auto saved = graphicsSettings();
      check(!setGraphicsSettings(invalid) && graphicsSettings() == saved,
            "invalid display aspect changed settings"); }
    setGraphicsSettings({});

    const uint32_t block = memory->allocate(0x10000);
    check(block != 0, "menu fixture allocation failed");
    struct Cleanup { uint32_t block; GameLanguage language; ~Cleanup() {
        setGraphicsSettings({}); setFieldOfViewSetting(0); setGameLanguageSetting(language); memory->release(block);
    } } cleanup{block, gameLanguageSetting()};
    auto* base = memory->base();
    std::memset(base + block, 0, 0x10000);
    const uint32_t button = block, parent = block + 0x1000, message = block + 0x2000;
    auto call = ctx;
    call.r3.u64 = button;
    sub_8239EC58(call, base); // Original CMWnd_CubeButton base constructor.
    call.r3.u64 = parent;
    sub_8244E650(call, base);
    memory->write32(button, 0x82074850); // The original factory's final vtable.
    memory->write32(button + 16, parent);
    memory->write32(button + 84, 1);
    check(memory->read32(0x82074850 + 0x14) == 0x823980A8 &&
          memory->read32(0x82074850 + 0x108) == 0x823981D8 &&
          memory->read32(0x82074850 + 0x114) == 0x8239ECD8,
          "CubeButton original render/press/message ABI changed");
    auto string = [&](uint32_t object, const char* text) {
        memory->write32(object, 0x82065568);
        memory->write32(object + 4, object + 16);
        PPC_STORE_U16(object + 16, 0x4002); // Refcounted byte string, retained by fixture.
        std::memcpy(base + object + 18, text, std::strlen(text) + 1);
    };
    string(block + 0x3000, "SCRIPT_PRESSED");
    string(block + 0x3100, "darkrecomp.bloom");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3100;
    sub_8239F0E0(call, base); // Original property parser must populate the binding.
    check(memory->read32(button + 348) == block + 0x3110, "SCRIPT_PRESSED did not bind to the expected CStr field");
    string(block + 0x3300, "ALWAYSPAINT");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3300; call.r6.u64 = block + 0x3100;
    sub_82397F10(call, base);
    check((base[button + 396] & 128) != 0, "native row would not refresh its current label");
    auto key = [&](unsigned code) {
        memory->write32(message, 3);
        memory->write32(message + 8, code);
        auto dispatch = ctx;
        dispatch.r3.u64 = button; dispatch.r4.u64 = message;
        sub_8239ECD8(dispatch, base);
        check(dispatch.r1.u64 == ctx.r1.u64 && dispatch.r31.u64 == ctx.r31.u64,
              "menu dispatch corrupted guest stack/nonvolatile register");
    };
    takeDisplaySettingsSaveRequest();
    key(226);
    check(!graphicsSettings().bloom && takeDisplaySettingsSaveRequest(), "Left did not toggle/persist native bloom");
    key(226 | 0x8000);
    check(!graphicsSettings().bloom && !takeDisplaySettingsSaveRequest(), "release event changed bloom twice");
    key(227);
    check(graphicsSettings().bloom, "Right did not toggle native bloom");
    key(228); // Original confirm dispatch must reach the pressed callback.
    check(!graphicsSettings().bloom, "original Confirm did not activate native row");
    call = ctx; call.r3.u64 = button; call.r4.u64 = message;
    sub_823981D8(call, base);
    check(graphicsSettings().bloom && call.r3.u32 == 1, "mouse/pressed callback did not activate native row");
    memory->write32(button + 84, 0);
    key(226);
    check(graphicsSettings().bloom, "inactive row responded to left/right");
    // Bind the new row through the original property parser and input path.
    string(block + 0x3400, "darkrecomp.motionblur");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3400;
    sub_8239F0E0(call, base);
    memory->write32(button + 84, 1);
    takeDisplaySettingsSaveRequest();
    key(227);
    check(graphicsSettings().motionBlur && graphicsSettings().bloom && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.motionblur").find("ON") != std::string::npos,
          "native Motion Blur row did not enable/persist independently of bloom");
    key(227 | 0x8000);
    check(graphicsSettings().motionBlur && !takeDisplaySettingsSaveRequest(), "key release toggled motion blur twice");
    key(226);
    check(!graphicsSettings().motionBlur && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.motionblur").find("OFF") != std::string::npos,
          "native Motion Blur row did not disable/persist");
    // The Controls menu uses the same original value-button callbacks.
    auto& mouseInput = nativeInput();
    const float previousMouseSensitivity = mouseInput.mouseSensitivity();
    const auto beforeMouseGraphics = graphicsSettings();
    const auto beforeMouseFov = fieldOfViewSetting();
    check(mouseInput.setMouseSensitivity(1), "seed mouse sensitivity menu fixture");
    string(block + 0x3800, "darkrecomp.mouse_sensitivity");
    call = ctx; call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3800;
    sub_8239F0E0(call, base);
    takeMouseSensitivitySaveRequest();
    takeDisplaySettingsSaveRequest();
    key(227);
    check(mouseInput.mouseSensitivity() == 1.1f && takeMouseSensitivitySaveRequest() &&
          videoSettingLabel("darkrecomp.mouse_sensitivity").find("1.1X") != std::string::npos,
          "Right did not adjust mouse sensitivity or request persistence");
    key(227 | 0x8000);
    check(mouseInput.mouseSensitivity() == 1.1f && !takeMouseSensitivitySaveRequest(),
          "release changed mouse sensitivity twice");
    key(226);
    check(mouseInput.mouseSensitivity() == 1 && takeMouseSensitivitySaveRequest(),
          "Left did not decrease mouse sensitivity");
    key(228);
    check(mouseInput.mouseSensitivity() == 1.1f && takeMouseSensitivitySaveRequest(),
          "Confirm did not adjust mouse sensitivity");
    call = ctx; call.r3.u64 = button;
    sub_823981D8(call, base);
    check(mouseInput.mouseSensitivity() == 1.2f && call.r3.u32 == 1 && takeMouseSensitivitySaveRequest(),
          "mouse pressed callback did not adjust mouse sensitivity");
    mouseInput.setMouseSensitivity(std::nextafter(10.f, 0.f));
    key(227);
    check(mouseInput.mouseSensitivity() == 10 && takeMouseSensitivitySaveRequest(),
          "mouse step skipped the maximum");
    key(227);
    check(mouseInput.mouseSensitivity() == 10 && !takeMouseSensitivitySaveRequest(),
          "maximum mouse sensitivity changed or requested a redundant save");
    key(226);
    check(mouseInput.mouseSensitivity() == 9.9f && takeMouseSensitivitySaveRequest(), "fine mouse step failed");
    mouseInput.setMouseSensitivity(0.1f);
    key(226);
    check(mouseInput.mouseSensitivity() == 0.1f && !takeMouseSensitivitySaveRequest(),
          "minimum mouse sensitivity wrapped or requested a redundant save");
    mouseInput.setMouseSensitivity(10);
    key(227);
    check(mouseInput.mouseSensitivity() == 10 && !takeMouseSensitivitySaveRequest(),
          "maximum mouse sensitivity wrapped or requested a redundant save");
    check(!changeVideoSetting("darkrecomp.mouse_sensitivity", 0) &&
          !changeVideoSetting("darkrecomp.mouse_sensitivity", 2) && mouseInput.mouseSensitivity() == 10 &&
          !takeMouseSensitivitySaveRequest(), "invalid direction changed or persisted mouse sensitivity");
    reportMouseSensitivitySave(false);
    const auto failedMouseLabel = videoSettingLabel("darkrecomp.mouse_sensitivity");
    check(failedMouseLabel.find("SAVE FAILED") != std::string::npos && failedMouseLabel.size() - 4 == 16,
          "mouse save failure is invisible or changes value-button width");
    initializeNativeMenuText(true, 1);
    const auto russianFailedMouseLabel = videoSettingLabel("darkrecomp.mouse_sensitivity");
    check(russianFailedMouseLabel != failedMouseLabel &&
          russianFailedMouseLabel.find(nativeMenuText("SAVE FAILED")) != std::string::npos &&
          russianFailedMouseLabel.size() - 4 == 16,
          "Russian mouse save failure is untranslated or changes value-button width");
    reportMouseSensitivitySave(true);
    check(videoSettingLabel("darkrecomp.mouse_sensitivity").find("10X") != std::string::npos,
          "Russian menu changed the numeric mouse multiplier");
    initializeNativeMenuText(false, 1);
    const auto mouseLabel = videoSettingLabel("darkrecomp.mouse_sensitivity");
    check(mouseLabel.find("10X") != std::string::npos && mouseLabel.size() - 4 == 16 &&
          graphicsSettings() == beforeMouseGraphics && fieldOfViewSetting() == beforeMouseFov &&
          !takeDisplaySettingsSaveRequest(), "mouse setting altered graphics preferences or value-button width");
    mouseInput.setMouseSensitivity(previousMouseSensitivity);
    const auto previousMovement = movementStyle();
    setMovementStyle(MovementStyle::Original);
    string(block + 0x3800, "darkrecomp.movement_style");
    call = ctx; call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3800;
    sub_8239F0E0(call, base);
    takeMovementStyleSaveRequest();
    key(227);
    check(movementStyle() == MovementStyle::Alternate && takeMovementStyleSaveRequest() &&
          videoSettingLabel("darkrecomp.movement_style").find("ALTERNATE MOVEMENT") != std::string::npos,
          "Original Controls dispatch must select and persist Alternate Movement");
    check(videoSettingLabel("darkrecomp.movement_style").size() == 26, "Full alternate label retains eleven-cell hit width");
    key(227 | 0x8000);
    check(movementStyle() == MovementStyle::Alternate && !takeMovementStyleSaveRequest(), "release cycled movement twice");
    key(228);
    check(movementStyle() == MovementStyle::Original && takeMovementStyleSaveRequest(), "Confirm selects Original");
    call = ctx; call.r3.u64 = button;
    sub_823981D8(call, base);
    check(movementStyle() == MovementStyle::Alternate && takeMovementStyleSaveRequest(), "Click selects Alternate");
    key(226);
    check(movementStyle() == MovementStyle::Original && takeMovementStyleSaveRequest(), "Left cycles movement backwards");
    check(!changeVideoSetting("darkrecomp.movement_style", 0) && !takeMovementStyleSaveRequest(), "Invalid movement direction");
    reportMovementStyleSave(false);
    check(videoSettingLabel("darkrecomp.movement_style").find("SAVE FAILED") != std::string::npos &&
          videoSettingLabel("darkrecomp.movement_style").size() == 26, "Movement save failure must retain menu width");
    reportMovementStyleSave(true);
    check(graphicsSettings() == beforeMouseGraphics && fieldOfViewSetting() == beforeMouseFov &&
          !takeDisplaySettingsSaveRequest(), "Movement menu must not change display preferences");
    setMovementStyle(previousMovement);
    string(block + 0x3500, "darkrecomp.antialiasing");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3500;
    sub_8239F0E0(call, base);
    const auto beforeAA = graphicsSettings();
    takeDisplaySettingsSaveRequest();
    check(!changeVideoSetting("darkrecomp.antialiasing", 0) &&
          !changeVideoSetting("darkrecomp.antialiasing", 2) && graphicsSettings() == beforeAA &&
          !takeDisplaySettingsSaveRequest(), "invalid antialiasing direction changed or persisted settings");
    auto expectedAA = beforeAA;
    const auto checkAALabel = [&](const char* label) {
        check(videoSettingLabel("darkrecomp.antialiasing").find(label) != std::string::npos,
              "native antialiasing label does not match its selected mode");
    };
    for (const auto [mode, label] : {std::pair{AntialiasingMode::FXAA, "FXAA"}, {AntialiasingMode::SMAA, "SMAA"},
                                    {AntialiasingMode::MSAA2x, "MSAA 2X"}, {AntialiasingMode::MSAA4x, "MSAA 4X"},
                                    {AntialiasingMode::MSAA8x, "MSAA 8X"}, {AntialiasingMode::Off, "OFF"}}) {
        key(227);
        expectedAA.antialiasing = mode;
        check(graphicsSettings() == expectedAA && takeDisplaySettingsSaveRequest(),
              "Right skipped an antialiasing mode, failed to wrap or changed another setting");
        checkAALabel(label);
        key(227 | 0x8000); key(227 | 0x8000);
        check(graphicsSettings() == expectedAA && !takeDisplaySettingsSaveRequest(),
              "repeated release messages advanced antialiasing again");
    }
    for (const auto [mode, label] : {std::pair{AntialiasingMode::MSAA8x, "MSAA 8X"}, {AntialiasingMode::MSAA4x, "MSAA 4X"},
                                    {AntialiasingMode::MSAA2x, "MSAA 2X"}, {AntialiasingMode::SMAA, "SMAA"},
                                    {AntialiasingMode::FXAA, "FXAA"}, {AntialiasingMode::Off, "OFF"}}) {
        key(226);
        expectedAA.antialiasing = mode;
        check(graphicsSettings() == expectedAA && takeDisplaySettingsSaveRequest(),
              "Left skipped an antialiasing mode, failed to wrap or changed another setting");
        checkAALabel(label);
        key(226 | 0x8000);
        check(graphicsSettings() == expectedAA && !takeDisplaySettingsSaveRequest(),
              "Left release advanced antialiasing again");
    }
    key(228);
    expectedAA.antialiasing = AntialiasingMode::FXAA;
    check(graphicsSettings() == expectedAA && takeDisplaySettingsSaveRequest(), "Confirm did not advance to FXAA");
    key(228 | 0x8000);
    check(graphicsSettings() == expectedAA && !takeDisplaySettingsSaveRequest(), "Confirm release advanced antialiasing again");
    call = ctx; call.r3.u64 = button; call.r4.u64 = message;
    sub_823981D8(call, base);
    expectedAA.antialiasing = AntialiasingMode::SMAA;
    check(graphicsSettings() == expectedAA && takeDisplaySettingsSaveRequest(), "mouse/pressed callback did not advance to SMAA");
    memory->write32(button + 84, 0);
    key(227);
    check(graphicsSettings() == expectedAA && !takeDisplaySettingsSaveRequest(), "inactive row advanced antialiasing");
    memory->write32(button + 84, 1);
    setGraphicsSettings(beforeAA);
    const auto before = graphicsSettings();
    while(takeDisplaySettingsSaveRequest()) {}
    check(!changeVideoSetting("darkrecomp.gamma", -1) && !changeVideoSetting("darkrecomp.gamma", 1) &&
          videoSettingLabel("darkrecomp.gamma").empty() && graphicsSettings() == before &&
          !takeDisplaySettingsSaveRequest(), "retired native gamma action changed settings or requested persistence");
    string(block + 0x3700, "darkrecomp.brightness");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3700;
    sub_8239F0E0(call, base);
    while(takeDisplaySettingsSaveRequest()) {}
    key(226);
    auto dimmer = before; dimmer.brightnessPercent = 95;
    check(graphicsSettings() == dimmer && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.brightness").find("95%") != std::string::npos,
          "brightness row did not dim independently through original input dispatch");
    key(226 | 0x8000);
    check(graphicsSettings() == dimmer && !takeDisplaySettingsSaveRequest(), "brightness changed on key release");
    key(227);
    check(graphicsSettings() == before && takeDisplaySettingsSaveRequest(), "brightness did not return to neutral");
    key(228);
    auto brighter = before; brighter.brightnessPercent = 105;
    check(graphicsSettings() == brighter && takeDisplaySettingsSaveRequest(), "Confirm did not increase brightness");
    call = ctx; call.r3.u64 = button; call.r4.u64 = message;
    sub_823981D8(call, base);
    brighter.brightnessPercent = 110;
    check(graphicsSettings() == brighter && takeDisplaySettingsSaveRequest(), "Pressed callback did not increase brightness");
    for (int i=0;i<40;++i) changeVideoSetting("darkrecomp.brightness",-1);
    check(graphicsSettings().brightnessPercent==50,"brightness lower bound wrapped");
    for (int i=0;i<40;++i) changeVideoSetting("darkrecomp.brightness",1);
    check(graphicsSettings().brightnessPercent==200,"brightness upper bound wrapped");
    setGraphicsSettings(before);
    // Subtitle size uses the same original button input path and persists live.
    string(block + 0x3900, "darkrecomp.subtitle_scale");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3900;
    sub_8239F0E0(call, base);
    while (takeDisplaySettingsSaveRequest()) {}
    key(227);
    auto largerSubtitles = before; largerSubtitles.subtitleScalePercent = 110;
    check(graphicsSettings() == largerSubtitles && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.subtitle_scale").find("110%") != std::string::npos,
          "Right did not enlarge subtitles independently or request persistence");
    key(227 | 0x8000);
    check(graphicsSettings() == largerSubtitles && !takeDisplaySettingsSaveRequest(),
          "key release changed subtitle size twice");
    key(226);
    check(graphicsSettings() == before && takeDisplaySettingsSaveRequest(), "Left did not restore original subtitle size");
    key(226);
    auto smallerSubtitles = before; smallerSubtitles.subtitleScalePercent = 90;
    check(graphicsSettings() == smallerSubtitles && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.subtitle_scale").find("90%") != std::string::npos,
          "Left did not shrink subtitles independently or request persistence");
    key(227);
    check(graphicsSettings() == before && takeDisplaySettingsSaveRequest(), "Right did not restore original subtitle size");
    key(228);
    check(graphicsSettings() == largerSubtitles && takeDisplaySettingsSaveRequest(), "Confirm did not enlarge subtitles");
    call = ctx; call.r3.u64 = button;
    sub_823981D8(call, base);
    largerSubtitles.subtitleScalePercent = 120;
    check(graphicsSettings() == largerSubtitles && call.r3.u32 == 1 && takeDisplaySettingsSaveRequest(),
          "pressed callback did not enlarge subtitles");
    memory->write32(button + 84, 0);
    key(227);
    check(graphicsSettings() == largerSubtitles && !takeDisplaySettingsSaveRequest(),
          "inactive subtitle size row consumed input");
    memory->write32(button + 84, 1);
    for (int i = 0; i < 30; ++i) changeVideoSetting("darkrecomp.subtitle_scale", -1);
    check(graphicsSettings().subtitleScalePercent == 50, "subtitle size lower bound wrapped");
    for (int i = 0; i < 30; ++i) changeVideoSetting("darkrecomp.subtitle_scale", 1);
    check(graphicsSettings().subtitleScalePercent == 200, "subtitle size upper bound wrapped");
    while (takeDisplaySettingsSaveRequest()) {}
    check(!changeVideoSetting("darkrecomp.subtitle_scale", 0) && !changeVideoSetting("darkrecomp.subtitle_scale", 2) &&
          graphicsSettings().subtitleScalePercent == 200 && !takeDisplaySettingsSaveRequest(),
          "invalid direction changed or persisted subtitle size");
    auto customSubtitles = before; customSubtitles.subtitleScalePercent = 137;
    setGraphicsSettings(customSubtitles);
    check(videoSettingLabel("darkrecomp.subtitle_scale").find("137%") != std::string::npos,
          "subtitle row rounded an untouched saved percentage");
    changeVideoSetting("darkrecomp.subtitle_scale", 1);
    check(graphicsSettings().subtitleScalePercent == 147, "subtitle row discarded a custom saved percentage");
    setGraphicsSettings(before);
    // Select the language through the original CubeButton property parser,
    // directional messages, Confirm dispatch and pressed callback. Preference
    // changes must request persistence without changing any graphics setting.
    string(block + 0x3800, "darkrecomp.language");
    call = ctx;
    call.r3.u64 = button; call.r4.u64 = block + 0x3200;
    call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3800;
    sub_8239F0E0(call, base);
    setGameLanguageSetting(GameLanguage::System);
    while (takeDisplaySettingsSaveRequest()) {}
    for (const auto language : {GameLanguage::English, GameLanguage::German, GameLanguage::French,
                               GameLanguage::Spanish, GameLanguage::Italian, GameLanguage::System}) {
        key(227);
        check(gameLanguageSetting() == language && graphicsSettings() == before && takeDisplaySettingsSaveRequest(),
              "language row skipped a supported language, failed to wrap or changed graphics settings");
        const auto display = language == GameLanguage::System ? std::wstring_view(L"System") : gameLanguageDisplayName(language);
        std::string expectedLanguage(display.begin(), display.end());
        for (char& glyph : expectedLanguage)
            if (glyph >= 'a' && glyph <= 'z') glyph = char(glyph - 'a' + 'A');
        check(videoSettingLabel("darkrecomp.language").find(expectedLanguage) != std::string::npos,
              "language row label differs from the selected preference");
        key(227 | 0x8000);
        check(gameLanguageSetting() == language && !takeDisplaySettingsSaveRequest(),
              "language release event changed or saved the selection twice");
    }
    key(226);
    check(gameLanguageSetting() == GameLanguage::Italian && takeDisplaySettingsSaveRequest(),
          "Left did not wrap System language to Italian");
    key(228);
    check(gameLanguageSetting() == GameLanguage::System && takeDisplaySettingsSaveRequest(),
          "original Confirm did not cycle the language preference");
    call = ctx; call.r3.u64 = button; call.r4.u64 = message;
    sub_823981D8(call, base);
    check(gameLanguageSetting() == GameLanguage::English && call.r3.u32 == 1 && takeDisplaySettingsSaveRequest(),
          "mouse/pressed callback did not change and save language");
    memory->write32(button + 84, 0);
    key(227);
    check(gameLanguageSetting() == GameLanguage::English && !takeDisplaySettingsSaveRequest(),
          "inactive language row consumed directional input");
    memory->write32(button + 84, 1);
    check(!changeVideoSetting("darkrecomp.language", 0) && gameLanguageSetting() == GameLanguage::English &&
          !takeDisplaySettingsSaveRequest() && graphicsSettings() == before,
          "invalid language direction changed settings");
    check(!changeVideoSetting("cg_prevmenu()", 1) && graphicsSettings() == before,
          "non-PC script was consumed by native settings");
    auto flickerSettings = graphicsSettings(); flickerSettings.reduceLightFlicker = false;
    check(setGraphicsSettings(flickerSettings), "seed original flicker setting");
    (void)takeDisplaySettingsSaveRequest();
    for (int direction : {1, -1}) {
        check(changeVideoSetting("darkrecomp.reduce_light_flicker", direction) &&
              graphicsSettings().reduceLightFlicker && takeDisplaySettingsSaveRequest() &&
              videoSettingLabel("darkrecomp.reduce_light_flicker").find("ON") != std::string::npos,
              "light flicker reduction did not enable immediately and request persistence");
        check(changeVideoSetting("darkrecomp.reduce_light_flicker", direction) &&
              graphicsSettings() == flickerSettings && takeDisplaySettingsSaveRequest() &&
              videoSettingLabel("darkrecomp.reduce_light_flicker").find("OFF") != std::string::npos,
              "light flicker reduction did not restore original settings");
    }
    check(!changeVideoSetting("darkrecomp.reduce_light_flicker", 0) && graphicsSettings() == flickerSettings &&
          !takeDisplaySettingsSaveRequest(), "invalid flicker setting direction changed state");
    for (const auto action : {"darkrecomp.vsync", "darkrecomp.mode", "darkrecomp.fps", "darkrecomp.resolution", "darkrecomp.aspect"}) {
        check(changeVideoSetting(action, 1) && validGraphicsSettings(graphicsSettings()), "native option change failed");
        check(!videoSettingLabel(action).empty(), "native option has no label");
    }
    while (takeDisplaySettingsSaveRequest()) {}
    auto aspectSelection = graphicsSettings(); aspectSelection.aspectMode = DisplayAspectMode::Auto;
    check(setGraphicsSettings(aspectSelection) && changeVideoSetting("darkrecomp.aspect", 1) &&
          graphicsSettings().aspectMode == DisplayAspectMode::Stretch4x3 && takeDisplaySettingsSaveRequest() &&
          videoSettingLabel("darkrecomp.aspect").find("4:3 STRETCH") != std::string::npos,
          "aspect menu did not select, label and persist 4:3 stretch");
    check(changeVideoSetting("darkrecomp.aspect", 1) && graphicsSettings().aspectMode == DisplayAspectMode::Auto &&
          takeDisplaySettingsSaveRequest() && videoSettingLabel("darkrecomp.aspect").find("AUTO") != std::string::npos,
          "aspect menu did not wrap back to Auto");
    const auto beforeBadAspectDirection = graphicsSettings();
    check(!changeVideoSetting("darkrecomp.aspect", 0) && graphicsSettings() == beforeBadAspectDirection,
          "invalid aspect direction changed settings");
    auto resolutionSelection = graphicsSettings(); resolutionSelection.renderHeight = 360;
    setGraphicsSettings(resolutionSelection);
    for (const auto height : {480u,540u,600u,720u,1080u,1440u,2160u,360u}) {
        changeVideoSetting("darkrecomp.resolution", 1);
        check(graphicsSettings().renderHeight == height, "resolution menu skipped a supported setting or failed to wrap");
        check(videoSettingLabel("darkrecomp.resolution").find(std::to_string(height) + "P") != std::string::npos,
              "resolution label does not match the selected height");
    }
    setFieldOfViewSetting(114.25f);
    check(videoSettingLabel("darkrecomp.fov").find("114.25") != std::string::npos, "menu rounded untouched FOV");
    changeVideoSetting("darkrecomp.fov", -1);
    check(fieldOfViewSetting() == 114, "FOV decrement failed");
    setFieldOfViewSetting(60);
    changeVideoSetting("darkrecomp.fov", -1);
    check(fieldOfViewSetting() == 0, "FOV Original is unreachable");
    changeVideoSetting("darkrecomp.fov", -1);
    check(fieldOfViewSetting() == 0, "FOV slider must clamp at Original instead of wrapping");
    check(nativeMenuSliderPosition("darkrecomp.fov") == 0, "Original FOV must be the left endpoint");
    changeVideoSetting("darkrecomp.fov", 1);
    check(fieldOfViewSetting() > 86 && fieldOfViewSetting() < 88, "FOV slider must increase from original baseline");
    check(setNativeMenuSliderPosition("darkrecomp.fov", 1) && fieldOfViewSetting() == 120,
          "FOV slider maximum");
    check(setNativeMenuSliderPosition("darkrecomp.fov", 0) && fieldOfViewSetting() == 0,
          "FOV slider must restore untouched Original handling");
    reportDisplaySettingsSave(false);
    check(videoSettingLabel("darkrecomp.bloom").find("SAVE FAILED") != std::string::npos, "save failure is invisible in menu");
    reportDisplaySettingsSave(true);
    // The engine gives small text two glyphs per cell. Dynamic values must
    // fit the authored eight-cell column without a font change or word wrap.
    for (const auto action : {"darkrecomp.fov", "darkrecomp.bloom", "darkrecomp.reduce_light_flicker", "darkrecomp.vsync",
                              "darkrecomp.fps", "darkrecomp.resolution", "darkrecomp.mode", "darkrecomp.aspect", "darkrecomp.motionblur", "darkrecomp.antialiasing", "darkrecomp.brightness", "darkrecomp.language", "darkrecomp.subtitle_scale"}) {
        for (int i = 0; i < 128; ++i) {
            for (bool saved : {true, false}) {
                reportDisplaySettingsSave(saved);
                const auto text = videoSettingLabel(action);
                check(text.starts_with("sc, ") && text.size() - 4 == 16 && text.starts_with("sc, < ") && text.ends_with(" >"),
                      "setting value changed the original button glyph width or font size");
            }
            changeVideoSetting(action, 1);
        }
    }
    reportDisplaySettingsSave(true);
    setGraphicsSettings(before);
    check(graphicsSettings().anisotropyLevels == 16, "texture filtering must default to 16x");
    for (unsigned level : {8u, 4u, 2u, 1u, 16u}) {
        check(changeVideoSetting("darkrecomp.anisotropy", -1) && graphicsSettings().anisotropyLevels == level &&
              takeDisplaySettingsSaveRequest(), "texture filtering did not step/wrap and request persistence");
        check(videoSettingLabel("darkrecomp.anisotropy").find(level == 1 ? "ORIGINAL" : std::to_string(level) + "X") !=
              std::string::npos, "filtering row label does not match selected level");
    }
    while (takeDisplaySettingsSaveRequest()) {}
    check(!activateNativeMenuAction("unknown") && !takeExitGameRequest(),
          "unknown action queued host work");
    for (const auto action : {"darkrecomp.exit"}) {
        string(block + 0x3900, action);
        call = ctx; call.r3.u64 = button; call.r4.u64 = block + 0x3200;
        call.r5.u64 = block + 0x3000; call.r6.u64 = block + 0x3900;
        sub_8239F0E0(call, base);
        key(226); key(227);
        check(!takeExitGameRequest(), "directional input activated host action");
        key(228);
        check(takeExitGameRequest(), "Confirm did not queue host action");
        key(228 | 0x8000);
        check(!takeExitGameRequest(), "release queued duplicate host action");
        call = ctx; call.r3.u64 = button;
        sub_823981D8(call, base);
        check(call.r3.u32 == 1 && takeExitGameRequest(),
              "pressed callback did not queue host action");
        check(!takeExitGameRequest() && !takeDisplaySettingsSaveRequest(),
              "host action consumed more than once or requested display save");
    }
    initializeNativeMenuText(true, 1);
    check(videoSettingLabel("darkrecomp.fov").size() == 20 &&
          videoSettingLabel("darkrecomp.mode").size() == 20 &&
          videoSettingLabel("darkrecomp.aspect").size() == 20,
          "Russian values changed the original button hit width");
    reportDisplaySettingsSave(false);
    check(videoSettingLabel("darkrecomp.bloom").find("\xce\xd8\xc8\xc1\xca\xc0") != std::string::npos,
          "Russian save failure remained in English");
    reportDisplaySettingsSave(true);
    std::puts("Native video settings: shader flags, resolution, original button ABI, filtering, host actions, Russian labels and persistence passed; no rendering performed.");
}
