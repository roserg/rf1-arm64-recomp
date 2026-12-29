#pragma once

#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "shims/vpp_assets.h"
#include "vm/rf_vm.h"

namespace rf::shims {

class AudioOhos {
public:
    AudioOhos();
    ~AudioOhos();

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
        double pos = 0.0; // sample frame position in asset
        double step = 0.5; // asset_sr / 44100.0
        float volume = 1.0f;
        float pan = 0.0f; // -1 left .. +1 right
    };

    static int32_t on_write_data(OH_AudioRenderer* renderer, void* user_data, void* buffer, int32_t length);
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
    OH_AudioRenderer* renderer_ = nullptr;
    std::atomic<bool> ready_{false};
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
