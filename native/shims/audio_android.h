#pragma once

#include <aaudio/AAudio.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "shims/vpp_assets.h"
#include "vm/rf_vm.h"

namespace rf::shims {

class AudioAndroid {
public:
    AudioAndroid();
    ~AudioAndroid();

    bool init(const std::string& game_dir, const std::string& mod_name = "");
    void shutdown();
    void install_hooks(rf::vm::RfVm& vm);

    bool is_ready() const { return ready_.load(); }
    uint64_t sounds_played() const { return played_count_.load(); }

private:
    struct SoundAsset {
        int sample_rate = 22050;
        int channels = 1;
        std::vector<int16_t> samples; // interleaved mono or stereo PCM16
        float duration_sec() const {
            if (sample_rate <= 0 || channels <= 0) return 0.0f;
            return static_cast<float>(samples.size() / static_cast<size_t>(channels)) / static_cast<float>(sample_rate);
        }
    };

    struct Voice {
        bool active = false;
        bool looping = false;
        bool paused = false;
        int sig = 0;
        int handle = -1;
        const SoundAsset* asset = nullptr;
        double pos = 0.0;
        double step = 0.5;
        float volume = 1.0f;
        float pan = 0.0f;
    };

    bool open_stream();
    void close_stream();

    static aaudio_data_callback_result_t on_audio_ready(
        AAudioStream* stream, void* user_data, void* audio_data, int32_t num_frames);
    static void on_audio_error(
        AAudioStream* stream, void* user_data, aaudio_result_t error);

    void mix_into(int16_t* out_stereo, int num_frames);

    const SoundAsset* load_sound_by_handle(rf::vm::RfVm& vm, int handle);
    static bool decode_wav(const uint8_t* data, size_t size, SoundAsset& out);
    static bool decode_ms_adpcm(const uint8_t* data, size_t size, int channels, int block_align,
                                const int16_t* coef1, const int16_t* coef2, int num_coefs,
                                std::vector<int16_t>& out);

    int start_voice(rf::vm::RfVm& vm, int handle, float volume, float pan, bool looping, bool is_final_vol = false);
    void stop_voice(int sig);
    void stop_all_voices();
    bool is_voice_playing(int sig);
    void set_voice_volume(int sig, float volume);
    void set_voice_pan(int sig, float pan);
    void set_voice_paused(int sig, bool paused);
    bool is_voice_paused(int sig);

    VppAssetStore assets_;
    std::mutex stream_mu_;
    AAudioStream* stream_ = nullptr;
    int output_sample_rate_ = 44100;
    std::atomic<bool> ready_{false};
    std::atomic<bool> shutting_down_{false};
    std::atomic<uint64_t> played_count_{0};

    std::mutex mu_;
    std::unordered_map<std::string, SoundAsset> cache_;
    static constexpr int kMaxVoices = 64;
    Voice voices_[kMaxVoices] = {};
    int next_sig_ = 1;

    float listener_pos_[3] = { 0.0f, 0.0f, 0.0f };
    float listener_rvec_[3] = { 1.0f, 0.0f, 0.0f };
};

} // namespace rf::shims
