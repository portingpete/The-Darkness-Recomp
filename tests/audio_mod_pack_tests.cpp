#include "runtime/native/audio_mods.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>

using namespace DarkRecomp::Native;
namespace fs = std::filesystem;

namespace {
constexpr uint32_t frames = 3 * 32768;
constexpr XmaWaveSlice voice{52, 0x2000, 3 * 2048};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

uint8_t sampleByte(size_t at) {
    // Adjacent 64 KiB reads must differ even at the same offset in the window.
    return uint8_t((at * 73) ^ (at >> 8) ^ (at >> 16));
}

void fixture(const fs::path& path, bool television, uint64_t key) {
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    auto word = [&](uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) out.put(char(value >> shift));
    };
    out.write(television ? "DRPCM004" : "DRPCM003", 8);
    word(44100); word(1); word(frames); word(2); word(2);
    word(voice.index); word(voice.offset); word(voice.length);
    for (unsigned index = 0; index < 2; ++index) {
        word(uint32_t(key)); word(uint32_t(key >> 32)); word(index * 512);
    }
    for (size_t at = 0; at < frames * 2; ++at) out.put(char(sampleByte(at)));
    out.close();
}

void read(AudioModPack::Cursor& cursor, size_t offset, size_t count) {
    const auto view = cursor.take(count);
    check(view.size() == count, "unexpected end of PCM");
    for (size_t i = 0; i < count; ++i)
        check(view[i] == sampleByte(offset + i), "wrong PCM after another voice or a window refill");
}

void test(const fs::path& folder) {
    std::array<uint8_t, 2048> packet{};
    const auto key = AudioModPack::packetKey(packet.data());
    fixture(folder / "tv.drpcm", true, key);
    auto pack = AudioModPack::load(folder);
    check(pack->size() == 1 && pack->preloadedBytes() == 0, "TV track consumed the preload budget");
    check(!pack->match(key, key, 44100, 1, std::nullopt), "TV packets bound without a wave location");
    auto other = voice;
    other.offset++;
    check(!pack->match(key, key, 44100, 1, other), "TV packets replaced a different wave");

    auto first = pack->match(key, key, 44100, 1, voice);
    auto second = pack->match(key, key, 44100, 1, voice, 32768);
    check(first && second, "exact wave did not bind");
    first.accept(packet.data());
    second.accept(packet.data());
    pack.reset(); // Active cursors keep the validated file alive themselves.
    for (size_t i = 0; i < 2 * frames; i += 256) {
        read(first, i, 256);
        if (i < 2 * frames - 65536) read(second, 65536 + i, 256);
    }
    check(first.take(2).empty() && second.take(2).empty() && !first && !second,
          "cursor read beyond the last sample");

    packet[0] = 1;
    const auto ordinary = AudioModPack::packetKey(packet.data());
    fixture(folder / "ordinary.drpcm", false, ordinary);
    pack = AudioModPack::load(folder);
    check(pack->size() == 2 && pack->preloadedBytes() == 2 * frames,
          "ordinary PCM no longer preloaded exactly once");
    auto memory = pack->match(ordinary, ordinary, 44100, 1, voice);
    read(memory, 0, 256);
    auto wrong = pack->match(key, key, 44100, 1, voice);
    wrong.accept(packet.data());
    check(!wrong && wrong.take(2).empty(), "changed TV packets continued to stream");
}
}

int main() {
    try {
        const auto folder = fs::temp_directory_path() /
            ("dark-tv-cursor-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directory(folder), "cannot create private audio test directory");
        test(folder);
        check(fs::remove(folder / "tv.drpcm") && fs::remove(folder / "ordinary.drpcm") &&
              fs::remove(folder), "test files still in use");
        std::puts("TV cursors, refills, matching and regular PCM preload passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
