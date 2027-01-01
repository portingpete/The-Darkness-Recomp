#pragma once
#include "xma_source_probe.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace DarkRecomp::Native {
// Content keys use the bytes accepted by XmaRawDecoder. When a bonus
// programme shares its encoded packets with a stock voice, the bank slice
// must match as well. Neither case depends on paths or voice addresses.
class AudioModPack {
    static constexpr size_t packetSize = 2048;
    struct Packet { uint64_t hash; uint32_t frame; };
    // Keep the validated file open. Independent cursors may be playing
    // the same program at different offsets, including during a retune.
    struct FileSamples {
        std::mutex mutex;
        std::ifstream input;
        std::streamoff start;
        FileSamples(std::ifstream&& file, std::streamoff at) : input(std::move(file)), start(at) {}
        bool read(size_t offset, std::span<uint8_t> bytes) {
            std::lock_guard lock(mutex);
            input.clear();
            return input.seekg(start + std::streamoff(offset)) &&
                   input.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
        }
    };
    struct Track {
        uint32_t rate, channels, required;
        bool requireLocation = false;
        std::optional<XmaWaveSlice> wave;
        std::vector<Packet> packets;
        size_t sampleBytes;
        std::vector<uint8_t> samples;
        std::unique_ptr<FileSamples> file;
    };
    using Key = std::pair<uint64_t, uint64_t>;
    std::map<Key, std::vector<std::shared_ptr<const Track>>> starts_;
    size_t tracks_ = 0, preloadedBytes_ = 0;
    static uint64_t fingerprint(const uint8_t* data) {
        uint64_t value = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < packetSize; ++i) value = (value ^ data[i]) * 0x100000001b3ULL;
        return value;
    }
    static uint32_t word(std::istream& file) {
        uint8_t data[4];
        if (!file.read(reinterpret_cast<char*>(data), 4)) throw std::runtime_error("Short audio header");
        return data[0] | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
    }
    void add(std::ifstream& file, uint64_t bytes, uint64_t& preload) {
        char magic[8];
        if (!file.read(magic, 8)) throw std::runtime_error("Short audio header");
        // An appended TV program can share its carrier packets with an
        // original programme. Only the guest's exact bank slice distinguishes
        // those voices. Never bind these tracks from a packet prefix alone.
        const bool requireLocation = std::string_view(magic, 8) == "DRPCM004";
        const bool located = requireLocation || std::string_view(magic, 8) == "DRPCM003";
        if (!located && std::string_view(magic, 8) != "DRPCM002")
            throw std::runtime_error("Unknown audio pack format");
        auto track = std::make_shared<Track>();
        track->requireLocation = requireLocation;
        track->rate = word(file);
        track->channels = word(file);
        const uint32_t frames = word(file), count = word(file);
        track->required = word(file);
        if (located) {
            track->wave = XmaWaveSlice{word(file), word(file), word(file)};
            const auto& wave = *track->wave;
            if (wave.index > 0x7fffffffu || wave.offset > 0x7fffffffu || wave.length > 0x7fffffffu ||
                wave.length < (uint64_t(count) + 1) * packetSize)
                throw std::runtime_error("Invalid audio source extent");
        }
        const uint64_t size = uint64_t(frames) * track->channels * 2;
        if ((track->rate != 44100 && track->rate != 48000) || (track->channels != 1 && track->channels != 2) ||
            count < 2 || count > 65536 || !frames || frames % 512 || size > (768u << 20) ||
            track->required < 2 || track->required > (std::min)(64u, count) ||
            (located ? 40 : 28) + uint64_t(count)*12 + size != bytes)
            throw std::runtime_error("Invalid audio layout");
        track->packets.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t low = word(file), high = word(file);
            const auto frame = word(file);
            if (frame > frames || frame % 512 || (!i && frame) || (i && frame < track->packets.back().frame))
                throw std::runtime_error("Invalid audio packet timeline");
            track->packets.push_back({low | (high << 32), frame});
        }
        track->sampleBytes = size_t(size);
        // The bonus TV bank contains hours of mutually exclusive programmes.
        // Loading short episodes up front can use the entire PCM budget
        // before the player switches on a TV. Give each playing voice a
        // private window and leave the preload budget for ordinary sounds.
        if (!requireLocation && size <= (256u << 20) && size <= preload) {
            track->samples.resize(size_t(size));
            if (!file.read(reinterpret_cast<char*>(track->samples.data()), std::streamsize(size)) ||
                file.peek() != std::char_traits<char>::eof()) throw std::runtime_error("Invalid PCM length");
            preload -= size;
            preloadedBytes_ += size_t(size);
        } else {
            const auto start = std::streamoff(bytes - size);
            if (file.tellg() != start || !file.seekg(0, std::ios::end) || file.tellg() != std::streamoff(bytes))
                throw std::runtime_error("Invalid streamed PCM length");
            track->file = std::make_unique<FileSamples>(std::move(file), start);
        }
        // Bind at stream start only. Unrelated programs may contain identical
        // silence in the middle, and a seek is not proof of the program's identity.
        const Key key{track->packets[0].hash, track->packets[1].hash};
        starts_[key].push_back(track);
        ++tracks_;
    }
public:
    static std::shared_ptr<const AudioModPack> load(const std::filesystem::path& directory) {
        auto pack = std::make_shared<AudioModPack>();
        uint64_t budget = 8ull << 30, preload = 512ull << 20;
        size_t files = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (++files > 256) throw std::runtime_error("Too many directory entries");
            if (entry.path().extension() != ".drpcm") continue;
            if (!std::filesystem::is_regular_file(entry.symlink_status()) || pack->tracks_ >= 64)
                throw std::runtime_error("Expected up to 64 regular .drpcm files");
            const auto bytes = entry.file_size();
            if (bytes > budget) throw std::runtime_error("Audio pack exceeds 8 GiB");
            std::ifstream file(entry.path(), std::ios::binary);
            pack->add(file, bytes, preload);
            budget -= bytes;
        }
        if (!pack->tracks_) throw std::runtime_error("No .drpcm files found");
        return pack;
    }
    size_t size() const { return tracks_; }
    size_t preloadedBytes() const { return preloadedBytes_; }
    class Cursor {
        friend class AudioModPack;
        std::shared_ptr<const Track> track_;
        std::vector<std::shared_ptr<const Track>> candidates_;
        size_t index_ = 0, offset_ = 0;
        // A decoder emits at most 512 bytes per subframe. Refill in
        // larger chunks and never hand out a span into another voice's cache.
        struct Window {
            uint8_t data[65536];
            size_t start = 0, size = 0;
        };
        std::unique_ptr<Window> window_;
        void confirm(size_t seen) {
            if (candidates_.size() != 1 || candidates_.front()->required > seen) return;
            track_ = std::move(candidates_.front());
            candidates_.clear();
        }
        void compare(size_t index, const uint8_t* packet) {
            const auto key = fingerprint(packet);
            std::erase_if(candidates_, [&](const auto& t) {
                return index >= t->packets.size() || t->packets[index].hash != key;
            });
            confirm(index + 1);
        }
    public:
        explicit operator bool() const { return bool(track_); }
        // Inspect only the two validated spans, in the order the decoder
        // will read them. Do not consume input or advance the PCM timeline.
        // accept() rechecks each packet when the decoder actually takes it.
        void preview(std::span<const uint8_t> first, std::span<const uint8_t> next) {
            const size_t split = first.size() / packetSize;
            const size_t count = (std::min)(size_t(64), split + next.size() / packetSize);
            for (size_t i = 2; i < count && !candidates_.empty(); ++i)
                compare(i, i < split ? first.data() + i * packetSize : next.data() + (i - split) * packetSize);
        }
        void accept(const uint8_t* packet) {
            if (track_) {
                if (index_ >= track_->packets.size() || track_->packets[index_++].hash != fingerprint(packet))
                    track_.reset();
            } else if (!candidates_.empty()) {
                compare(index_++, packet);
            }
        }
        // Advance past the original PCM emitted while waiting for confirmation.
        std::span<const uint8_t> take(size_t bytes) {
            if (!track_) {
                if (!candidates_.empty()) offset_ += bytes;
                return {};
            }
            if (offset_ > track_->sampleBytes || bytes > track_->sampleBytes - offset_) {
                track_.reset();
                return {};
            }
            const auto start = offset_;
            offset_ += bytes;
            if (!track_->file) return {track_->samples.data() + start, bytes};
            if (!window_) window_.reset(new (std::nothrow) Window);
            if (!window_ || bytes > sizeof(window_->data)) {
                track_.reset();
                return {};
            }
            if (start < window_->start || offset_ > window_->start + window_->size) {
                window_->start = start;
                window_->size = (std::min)(sizeof(window_->data), track_->sampleBytes - start);
                if (!track_->file->read(start, {window_->data, window_->size})) {
                    track_.reset();
                    return {};
                }
            }
            return {window_->data + (start - window_->start), bytes};
        }
    };
    static uint64_t packetKey(const uint8_t* packet) { return fingerprint(packet); }
    Cursor match(uint64_t first, uint64_t second, int rate, int channels,
                 std::optional<XmaWaveSlice> wave, uint64_t alreadyPlayed = 0, bool firstConsumed = false) const {
        Cursor result;
        const auto it = starts_.find({first, second});
        if (it == starts_.end()) return result;
        for (const auto& track : it->second) {
            if (track->requireLocation && !wave) continue;
            if (wave && track->wave && wave != track->wave) continue;
            if (track->rate == unsigned(rate) && track->channels == unsigned(channels) &&
                alreadyPlayed <= track->sampleBytes / (track->channels * 2))
                result.candidates_.push_back(track);
        }
        result.index_ = size_t(firstConsumed);
        result.offset_ = size_t(alreadyPlayed) * channels * 2;
        // A single matching bank record and packet pair disambiguate silent
        // openings before the other packets arrive. Keep checking on accept.
        if (wave && result.candidates_.size() == 1 && result.candidates_.front()->wave == wave)
            result.confirm(result.candidates_.front()->required);
        else result.confirm(2);
        return result;
    }
};
}
