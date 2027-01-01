#pragma once
namespace {
std::array<DWORD,8> sonyStatus{};
std::array<XINPUT_STATE,8> sonyStates{};
DWORD sonyMotorHost=99;
XINPUT_VIBRATION sonyMotors{};
DWORD WINAPI sonyFixtureState(DWORD host,XINPUT_STATE* output) noexcept {
    if(host>=8)return ERROR_INVALID_PARAMETER;*output=sonyStates[host];return sonyStatus[host];
}
DWORD WINAPI sonyFixtureCaps(DWORD host,DWORD,XINPUT_CAPABILITIES* output) noexcept {
    if(host>=8)return ERROR_INVALID_PARAMETER;
    *output={XINPUT_DEVTYPE_GAMEPAD,XINPUT_DEVSUBTYPE_GAMEPAD,XINPUT_CAPS_FFB_SUPPORTED,
        {0xf3ff,255,255,-1,-1,-1,-1},{65535,65535}};return sonyStatus[host];
}
DWORD WINAPI sonyFixtureMotors(DWORD host,XINPUT_VIBRATION* motors) noexcept {
    if(host>=8)return ERROR_INVALID_PARAMETER;sonyMotorHost=host;sonyMotors=*motors;return sonyStatus[host];
}
bool sonyFixtureKind(uint32_t host) {return host<4;}

std::array<DWORD, 3> discoveryOrder{};
std::atomic<unsigned> discoveryCount{0};
DWORD WINAPI noControllers(DWORD host, XINPUT_STATE* state) noexcept {
    *state = {};
    const unsigned i = discoveryCount.load();
    if (i < discoveryOrder.size()) {
        discoveryOrder[i] = host;
        discoveryCount.store(i + 1);
    }
    return ERROR_DEVICE_NOT_CONNECTED;
}
void testMixedControllerDiscovery() {
    // A Steam Input controller must not wait for every empty HID slot.
    // Check ordering, independent of system timer resolution.
    ControllerApi api{noControllers, sonyFixtureCaps, sonyFixtureMotors, &GetTickCount64};
    api.hostCount = 8;
    api.hidSlotCount = 4;
    api.playStation = sonyFixtureKind;
    discoveryCount.store(0);
    NativeInput input(api, true);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (discoveryCount.load() < discoveryOrder.size() && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    input.shutdownControllers();
    check(discoveryCount.load() == discoveryOrder.size() && discoveryOrder == std::array<DWORD, 3>{0, 4, 1},
          "Automatic discovery delayed the first XInput slot or skipped the second Sony slot");
}
}
static void testDualSenseInputRouting() {
    testMixedControllerDiscovery();
    const uint32_t region=memory->allocate(4096),output=region+1,rumble=region+64;
    check(region!=0,"DualSense routing allocation failed");
    const auto read16=[&](uint32_t address) {const auto* p=memory->base()+address;return uint16_t(uint16_t(p[0])<<8|p[1]);};
    ControllerApi api{sonyFixtureState,sonyFixtureCaps,sonyFixtureMotors,&GetTickCount64};
    api.hostCount=8;api.playStation=sonyFixtureKind;
    for(unsigned host=0;host<8;++host) {
        sonyStatus.fill(ERROR_DEVICE_NOT_CONNECTED);sonyStates={};sonyStatus[host]=ERROR_SUCCESS;
        sonyStates[host].Gamepad={XINPUT_GAMEPAD_A,90,180,-12000,20000,-25000,32767};
        NativeInput input(api);
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS,"Extended host slot did not drive guest zero");
        check(read16(output+4)==XINPUT_GAMEPAD_A && read16(output+8)==uint16_t(-12000) &&
              read16(output+14)==32767,"Sony routing changed guest state endianness/layout");
        check(input.promptSource()==(host<4?PromptInputSource::PlayStation:PromptInputSource::Controller),
              "Host family did not select the matching prompt source");
        check(input.getState(*memory,1,0,output+32)==ERROR_DEVICE_NOT_CONNECTED,"Extra host became a signed-in guest user");
        check(input.getCapabilities(*memory,0,0,output+64)==ERROR_SUCCESS,"Routed gamepad capabilities failed");
        memory->write32(rumble,(12000u<<16)|24000u);
        check(input.setState(*memory,0,0,rumble)==ERROR_SUCCESS && sonyMotorHost==host &&
              sonyMotors.wLeftMotorSpeed==12000 && sonyMotors.wRightMotorSpeed==24000,"Rumble went to another host device");
        input.shutdownControllers();
        check(!sonyMotors.wLeftMotorSpeed && !sonyMotors.wRightMotorSpeed,"Explicit shutdown left motors active");
    }
    sonyStatus.fill(ERROR_DEVICE_NOT_CONNECTED);sonyStates={};
    sonyStatus[0]=sonyStatus[4]=ERROR_SUCCESS;sonyStates[0].Gamepad.wButtons=XINPUT_GAMEPAD_A;
    sonyStates[4].Gamepad.wButtons=XINPUT_GAMEPAD_B;
    {
        NativeInput input(api);
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && input.promptSource()==PromptInputSource::PlayStation,
              "Sony primary selection failed");
        sonyStatus[0]=ERROR_DEVICE_NOT_CONNECTED;
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && read16(output+4)==XINPUT_GAMEPAD_B &&
              input.promptSource()==PromptInputSource::Controller,"Sony unplug did not fall back to XInput");
        sonyStatus[0]=ERROR_SUCCESS;
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && read16(output+4)==XINPUT_GAMEPAD_B,
              "Sony hotplug stole an existing primary controller");
        sonyStatus[4]=ERROR_DEVICE_NOT_CONNECTED;
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && input.promptSource()==PromptInputSource::PlayStation,
              "XInput unplug did not return to Sony input");
    }
    // The launcher can leave an idle virtual pad present while the real
    // controller connects, or Steam Input can be the only device with input.
    for (unsigned idle : {0u, 4u}) {
        const unsigned used = idle == 0 ? 4 : 0;
        sonyStatus.fill(ERROR_DEVICE_NOT_CONNECTED);sonyStates={};
        sonyStatus[idle]=ERROR_SUCCESS;
        sonyStates[idle].Gamepad.sThumbLX=100;
        NativeInput input(api);
        check(input.getCapabilities(*memory,0,0,output+64)==ERROR_SUCCESS,"Initial idle pad missing");
        memory->write32(rumble,0x10001000);
        check(input.setState(*memory,0,0,rumble)==ERROR_SUCCESS && sonyMotorHost==idle,"Idle pad rumble setup failed");
        sonyStatus[used]=ERROR_SUCCESS;
        sonyStates[used].Gamepad.wButtons=XINPUT_GAMEPAD_START;
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && read16(output+4)==XINPUT_GAMEPAD_START &&
              input.promptSource()==(used<4?PromptInputSource::PlayStation:PromptInputSource::Controller),
              "An unused controller hid the first active pad");
        check(sonyMotorHost==idle && !sonyMotors.wLeftMotorSpeed && !sonyMotors.wRightMotorSpeed,
              "Changing from an idle controller left it rumbling");
        sonyStates[used]={};
        sonyStates[idle].Gamepad.wButtons=XINPUT_GAMEPAD_Y;
        check(input.getState(*memory,0,0,output)==ERROR_SUCCESS && !read16(output+4) &&
              input.setState(*memory,0,0,rumble)==ERROR_SUCCESS && sonyMotorHost==used,
              "Other pad took over after the player claimed a controller");
    }
    memory->release(region);
    puts("DualSense routing: eight host slots, one guest, family prompts, hotplug and rumble shutdown passed.");
}
