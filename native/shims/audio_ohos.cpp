#include "audio_ohos.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "recomp/rf_recomp_rt.h"

namespace rf::shims {

namespace {

constexpr int kOutputSampleRate = 44100;
constexpr uint32_t kAddrSoundsArray = 0x01CD3BA8u; // rf::Sound[2600], stride 0x40
constexpr uint32_t kSoundStride     = 0x40u;
constexpr int      kMaxSounds       = 2600;
constexpr uint32_t kAddrSoundInited        = 0x01CFC5D0u;
constexpr uint32_t kAddrSoundBackend       = 0x01CFC5D4u;
constexpr uint32_t kAddrSoundEnabled       = 0x017543D8u;
constexpr uint32_t kAddrListenerVel        = 0x01CD3B78u; // Vector3 (12B)
constexpr uint32_t kAddrListenerPos        = 0x01CD3B88u; // Vector3 (12B) - read by snd_pc_calc_volume_3d / calculate_pan!
constexpr uint32_t kAddrGroupMasterVol     = 0x01CD3B94u; // float[4]
constexpr uint32_t kAddrListenerOrient     = 0x01CFC5A8u; // Matrix3 (36B) - read by snd_pc_calculate_pan!

inline uint16_t rd16(const uint8_t* p) {
    uint16_t v; std::memcpy(&v, p, 2); return v;
}
inline uint32_t rd32(const uint8_t* p) {
    uint32_t v; std::memcpy(&v, p, 4); return v;
}
inline float u32_to_f32(uint32_t u) {
    float f = 0.0f; std::memcpy(&f, &u, 4); return f;
}

static std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Standard MS-ADPCM adaptation table & default 7 coefficient pairs
static constexpr int kAdaptTable[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    768, 614, 512, 409, 307, 230, 230, 230
};
static constexpr int16_t kDefaultCoef1[7] = { 256, 512, 0, 192, 240, 460, 392 };
static constexpr int16_t kDefaultCoef2[7] = { 0, -256, 0, 64, 0, -208, -232 };

} // namespace

AudioOhos::AudioOhos() = default;

AudioOhos::~AudioOhos() {
    shutdown();
}

bool AudioOhos::init(const std::string& game_dir, const std::string& mod_name) {
    shutdown();
    assets_.index_directory(game_dir, mod_name);

    auto try_create = [&](OH_AudioStream_LatencyMode latency) -> bool {
        OH_AudioStreamBuilder* builder = nullptr;
        if (OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_RENDERER) != AUDIOSTREAM_SUCCESS || !builder) {
            return false;
        }
        OH_AudioStreamBuilder_SetSamplingRate(builder, kOutputSampleRate);
        OH_AudioStreamBuilder_SetChannelCount(builder, 2);
        OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_S16LE);
        OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW);
        OH_AudioStreamBuilder_SetLatencyMode(builder, latency);
        OH_AudioStreamBuilder_SetRendererInfo(builder, AUDIOSTREAM_USAGE_GAME);

        OH_AudioRenderer_Callbacks cbs {};
        cbs.OH_AudioRenderer_OnWriteData = &AudioOhos::on_write_data;
        OH_AudioStreamBuilder_SetRendererCallback(builder, cbs, this);

        OH_AudioRenderer* r = nullptr;
        OH_AudioStream_Result res = OH_AudioStreamBuilder_GenerateRenderer(builder, &r);
        OH_AudioStreamBuilder_Destroy(builder);
        if (res != AUDIOSTREAM_SUCCESS || !r) return false;

        if (OH_AudioRenderer_Start(r) != AUDIOSTREAM_SUCCESS) {
            OH_AudioRenderer_Release(r);
            return false;
        }
        renderer_ = r;
        return true;
    };

    if (!try_create(AUDIOSTREAM_LATENCY_MODE_FAST)) {
        if (!try_create(AUDIOSTREAM_LATENCY_MODE_NORMAL)) {
            return false;
        }
    }
    ready_.store(true);
    return true;
}

void AudioOhos::shutdown() {
    ready_.store(false);
    if (renderer_) {
        OH_AudioRenderer_Stop(renderer_);
        OH_AudioRenderer_Release(renderer_);
        renderer_ = nullptr;
    }
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) v.active = false;
    cache_.clear();
}

int32_t AudioOhos::on_write_data(OH_AudioRenderer*, void* user_data, void* buffer, int32_t length) {
    auto* self = static_cast<AudioOhos*>(user_data);
    if (!self || !buffer || length <= 0) return 0;
    int num_frames = length / 4; // 2 channels * 2 bytes (S16LE)
    self->mix_into(static_cast<int16_t*>(buffer), num_frames);
    return 0;
}

void AudioOhos::mix_into(int16_t* out_stereo, int num_frames) {
    std::memset(out_stereo, 0, static_cast<size_t>(num_frames) * 4u);
    std::lock_guard<std::mutex> lk(mu_);

    for (auto& v : voices_) {
        if (!v.active || v.paused || !v.asset || v.asset->samples.empty()) continue;
        const auto& smp = v.asset->samples;
        int ch = v.asset->channels;
        size_t total_frames = smp.size() / static_cast<size_t>(ch);
        if (total_frames == 0) { v.active = false; continue; }

        float vol = std::clamp(v.volume, 0.0f, 1.5f);
        float pan = std::clamp(v.pan, -1.0f, 1.0f);
        float gl = vol * (pan > 0.0f ? (1.0f - pan) : 1.0f);
        float gr = vol * (pan < 0.0f ? (1.0f + pan) : 1.0f);

        for (int i = 0; i < num_frames; ++i) {
            size_t idx = static_cast<size_t>(v.pos);
            if (idx >= total_frames) {
                if (v.looping) {
                    v.pos = std::fmod(v.pos, static_cast<double>(total_frames));
                    idx = static_cast<size_t>(v.pos);
                } else {
                    v.active = false;
                    break;
                }
            }
            float sl = 0.0f, sr = 0.0f;
            if (ch == 1) {
                sl = sr = static_cast<float>(smp[idx]);
            } else {
                sl = static_cast<float>(smp[idx * 2u + 0u]);
                sr = static_cast<float>(smp[idx * 2u + 1u]);
            }
            int32_t ml = static_cast<int32_t>(out_stereo[i * 2 + 0]) + static_cast<int32_t>(sl * gl);
            int32_t mr = static_cast<int32_t>(out_stereo[i * 2 + 1]) + static_cast<int32_t>(sr * gr);
            out_stereo[i * 2 + 0] = static_cast<int16_t>(std::clamp(ml, -32768, 32767));
            out_stereo[i * 2 + 1] = static_cast<int16_t>(std::clamp(mr, -32768, 32767));
            v.pos += v.step;
        }
    }
}

bool AudioOhos::decode_ms_adpcm(const uint8_t* data, size_t size, int channels, int block_align,
                                const int16_t* coef1, const int16_t* coef2, int num_coefs,
                                std::vector<int16_t>& out) {
    if (channels < 1 || channels > 2 || block_align < 7 * channels || num_coefs < 1) return false;
    size_t num_blocks = size / static_cast<size_t>(block_align);
    size_t header_bytes = static_cast<size_t>(7 * channels);
    size_t nibbles_per_block = (static_cast<size_t>(block_align) - header_bytes) * 2u;
    out.clear();
    out.reserve(num_blocks * (2u * channels + nibbles_per_block));

    for (size_t b = 0; b < num_blocks; ++b) {
        const uint8_t* blk = data + b * static_cast<size_t>(block_align);
        size_t off = 0;
        int pred[2] = {};
        int delta[2] = {};
        int s1[2] = {};
        int s2[2] = {};
        for (int c = 0; c < channels; ++c) pred[c] = std::min<int>(blk[off++], num_coefs - 1);
        for (int c = 0; c < channels; ++c) { delta[c] = static_cast<int16_t>(rd16(blk + off)); off += 2; }
        for (int c = 0; c < channels; ++c) { s1[c] = static_cast<int16_t>(rd16(blk + off)); off += 2; }
        for (int c = 0; c < channels; ++c) { s2[c] = static_cast<int16_t>(rd16(blk + off)); off += 2; }

        for (int c = 0; c < channels; ++c) out.push_back(static_cast<int16_t>(s2[c]));
        for (int c = 0; c < channels; ++c) out.push_back(static_cast<int16_t>(s1[c]));

        int ch_idx = 0;
        for (; off < static_cast<size_t>(block_align); ++off) {
            uint8_t byte = blk[off];
            for (int shift = 4; shift >= 0; shift -= 4) {
                int nib = (byte >> shift) & 0x0F;
                int snib = (nib >= 8) ? (nib - 16) : nib;
                int c = ch_idx;
                int p = (s1[c] * coef1[pred[c]] + s2[c] * coef2[pred[c]]) / 256;
                p += snib * delta[c];
                p = std::clamp(p, -32768, 32767);
                s2[c] = s1[c];
                s1[c] = p;
                delta[c] = (kAdaptTable[nib] * delta[c]) / 256;
                if (delta[c] < 16) delta[c] = 16;
                out.push_back(static_cast<int16_t>(p));
                ch_idx = (channels == 2) ? (1 - ch_idx) : 0;
            }
        }
    }
    return !out.empty();
}

bool AudioOhos::decode_wav(const uint8_t* data, size_t size, SoundAsset& out) {
    if (!data || size < 44) return false;
    if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return false;

    uint16_t fmt = 0, ch = 0, block_align = 0, bps = 0;
    uint32_t sr = 0;
    int16_t coef1[16] = {}, coef2[16] = {};
    int num_coefs = 7;
    std::memcpy(coef1, kDefaultCoef1, sizeof(kDefaultCoef1));
    std::memcpy(coef2, kDefaultCoef2, sizeof(kDefaultCoef2));

    const uint8_t* pcm_data = nullptr;
    size_t pcm_size = 0;

    size_t pos = 12;
    while (pos + 8 <= size) {
        uint32_t csz = rd32(data + pos + 4);
        const uint8_t* cbody = data + pos + 8;
        if (pos + 8 + csz > size) csz = static_cast<uint32_t>(size - (pos + 8));

        if (std::memcmp(data + pos, "fmt ", 4) == 0 && csz >= 16) {
            fmt = rd16(cbody + 0);
            ch = rd16(cbody + 2);
            sr = rd32(cbody + 4);
            block_align = rd16(cbody + 12);
            bps = rd16(cbody + 14);
            if (fmt == 2 && csz >= 22) {
                uint16_t nc = rd16(cbody + 20);
                if (nc > 0 && nc <= 16 && csz >= 22u + nc * 4u) {
                    num_coefs = nc;
                    for (int i = 0; i < num_coefs; ++i) {
                        coef1[i] = static_cast<int16_t>(rd16(cbody + 22 + i * 4));
                        coef2[i] = static_cast<int16_t>(rd16(cbody + 24 + i * 4));
                    }
                }
            }
        } else if (std::memcmp(data + pos, "data", 4) == 0) {
            pcm_data = cbody;
            pcm_size = csz;
            break;
        }
        pos += 8 + csz + (csz & 1u);
    }

    if (!pcm_data || pcm_size == 0 || (ch != 1 && ch != 2) || sr < 4000 || sr > 96000) return false;
    out.sample_rate = static_cast<int>(sr);
    out.channels = static_cast<int>(ch);

    if (fmt == 1) {
        if (bps == 8) {
            out.samples.resize(pcm_size);
            for (size_t i = 0; i < pcm_size; ++i) {
                out.samples[i] = static_cast<int16_t>((static_cast<int>(pcm_data[i]) - 128) << 8);
            }
            return true;
        }
        if (bps == 16) {
            size_t cnt = pcm_size / 2u;
            out.samples.resize(cnt);
            std::memcpy(out.samples.data(), pcm_data, cnt * 2u);
            return true;
        }
    } else if (fmt == 2) {
        return decode_ms_adpcm(pcm_data, pcm_size, ch, block_align, coef1, coef2, num_coefs, out.samples);
    }
    return false;
}

const AudioOhos::SoundAsset* AudioOhos::load_sound_by_handle(rf::vm::RfVm& vm, int handle) {
    if (handle < 0 || handle >= kMaxSounds) return nullptr;
    uint32_t snd_va = kAddrSoundsArray + static_cast<uint32_t>(handle) * kSoundStride;
    std::string fname = vm.read_cstr(snd_va, 32);
    if (fname.empty()) return nullptr;
    std::string key = to_lower_ascii(fname);

    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            return it->second.samples.empty() ? nullptr : &it->second;
        }
    }

    std::vector<uint8_t> raw;
    SoundAsset asset;
    if (assets_.read_file(fname, raw)) {
        decode_wav(raw.data(), raw.size(), asset);
    } else {
        static int miss_wav_logs = 0;
        if (miss_wav_logs++ < 30) {
            vm.logf("AudioOhos MISSING WAV: '%s' (handle=%d)", fname.c_str(), handle);
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    auto [it, inserted] = cache_.emplace(key, std::move(asset));
    vm.write_u8(snd_va + 0x3Du, it->second.samples.empty() ? 0u : 1u); // is_loaded
    return it->second.samples.empty() ? nullptr : &it->second;
}

int AudioOhos::start_voice(rf::vm::RfVm& vm, int handle, float volume, float pan, bool looping, bool is_final_vol) {
    if (!ready_.load()) return -1;
    const SoundAsset* asset = load_sound_by_handle(vm, handle);
    if (!asset) return -1;

    uint32_t snd_va = kAddrSoundsArray + static_cast<uint32_t>(handle) * kSoundStride;
    float base_vol = 1.0f;
    if (!is_final_vol) {
        base_vol = u32_to_f32(vm.read_u32(snd_va + 0x20));
        if (base_vol <= 0.0f || base_vol > 2.0f) base_vol = 1.0f;
    }

    std::lock_guard<std::mutex> lk(mu_);
    int slot = -1;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!voices_[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        // Steal oldest non-looping voice
        for (int i = 0; i < kMaxVoices; ++i) {
            if (!voices_[i].looping) { slot = i; break; }
        }
    }
    if (slot < 0) slot = 0;

    int sig = next_sig_++;
    if (next_sig_ > 0x3FFFFFFF) next_sig_ = 1;

    auto& v = voices_[slot];
    v.active = true;
    v.looping = looping;
    v.paused = false;
    v.sig = sig;
    v.handle = handle;
    v.asset = asset;
    v.pos = 0.0;
    v.step = static_cast<double>(asset->sample_rate) / static_cast<double>(kOutputSampleRate);
    v.volume = std::clamp(volume * base_vol, 0.0f, 1.5f);
    v.pan = std::clamp(pan, -1.0f, 1.0f);
    uint64_t pc = ++played_count_;
    if (pc <= 40) {
        std::string fn = vm.read_cstr(snd_va, 32);
        vm.logf("AudioOhos play #%llu: '%s' (sr=%d ch=%d vol=%.2f pan=%.2f loop=%d final=%d)",
                static_cast<unsigned long long>(pc), fn.c_str(),
                asset->sample_rate, asset->channels, v.volume, v.pan, looping ? 1 : 0, is_final_vol ? 1 : 0);
    }
    return sig;
}

void AudioOhos::stop_voice(int sig) {
    if (sig < 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) {
        if (v.active && v.sig == sig) {
            v.active = false;
            return;
        }
    }
}

void AudioOhos::stop_all_voices() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) v.active = false;
}

bool AudioOhos::is_voice_playing(int sig) {
    if (sig < 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& v : voices_) {
        if (v.active && v.sig == sig) return true;
    }
    return false;
}

void AudioOhos::set_voice_volume(int sig, float volume) {
    if (sig < 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) {
        if (v.active && v.sig == sig) {
            v.volume = std::clamp(volume, 0.0f, 1.5f);
            return;
        }
    }
}

void AudioOhos::set_voice_pan(int sig, float pan) {
    if (sig < 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) {
        if (v.active && v.sig == sig) {
            v.pan = std::clamp(pan, -1.0f, 1.0f);
            return;
        }
    }
}

void AudioOhos::set_voice_paused(int sig, bool paused) {
    if (sig < 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& v : voices_) {
        if (v.active && v.sig == sig) {
            v.paused = paused;
            return;
        }
    }
}

bool AudioOhos::is_voice_paused(int sig) {
    if (sig < 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& v : voices_) {
        if (v.active && v.sig == sig) return v.paused;
    }
    return false;
}

void AudioOhos::install_hooks(rf::vm::RfVm& vm) {
    vm.logf("AudioOhos: ready=%d, indexed %zu assets, installing native OHAudio hooks",
            ready_.load() ? 1 : 0, assets_.indexed_count());

    // 0x00521340: snd_ds_init -> return 0 (success) so RF enables full sound system!
    vm.hook_guest_address(0x00521340u, "ohaudio_snd_ds_init", [this](rf::vm::RfVm& v, uint32_t) {
        v.write_u32(kAddrSoundBackend, 1u);
        v.write_u8(kAddrSoundInited, 1u);
        v.write_u8(kAddrSoundEnabled, 1u);
        v.logf("AudioOhos: snd_ds_init hooked -> OHAudio 44.1kHz stereo active (ready=%d)", ready_.load() ? 1 : 0);
        v.ret_cdecl(0);
    });

    // 0x005434E0: snd_pc_do_frame (no-op; OHAudio callback thread mixes asynchronously)
    vm.hook_guest_address(0x005434E0u, "ohaudio_snd_pc_do_frame", [](rf::vm::RfVm& v, uint32_t) {
        v.ret_cdecl(0);
    });

    // 0x00543480: snd_pc_change_listener(pos, vel, orient)
    // CRITICAL: Must also update RF.exe guest globals 0x01CD3B88 (pos), 0x01CD3B78 (vel), 0x01CFC5A8 (orient)
    // because snd_pc_calc_volume_3d (0x00543C20) and snd_pc_calculate_pan (0x00543EA0) read them directly!
    vm.hook_guest_address(0x00543480u, "ohaudio_snd_pc_change_listener", [this](rf::vm::RfVm& v, uint32_t) {
        uint32_t pos_va = v.stack_arg(0);
        uint32_t vel_va = v.stack_arg(1);
        uint32_t orient_va = v.stack_arg(2);
        if (pos_va) {
            for (uint32_t i = 0; i < 3; ++i) {
                v.write_u32(kAddrListenerPos + i * 4u, v.read_u32(pos_va + i * 4u));
            }
        }
        if (vel_va) {
            for (uint32_t i = 0; i < 3; ++i) {
                v.write_u32(kAddrListenerVel + i * 4u, v.read_u32(vel_va + i * 4u));
            }
        }
        if (orient_va) {
            for (uint32_t i = 0; i < 9; ++i) {
                v.write_u32(kAddrListenerOrient + i * 4u, v.read_u32(orient_va + i * 4u));
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (pos_va) {
            listener_pos_[0] = u32_to_f32(v.read_u32(pos_va + 0));
            listener_pos_[1] = u32_to_f32(v.read_u32(pos_va + 4));
            listener_pos_[2] = u32_to_f32(v.read_u32(pos_va + 8));
        }
        if (orient_va) {
            listener_rvec_[0] = u32_to_f32(v.read_u32(orient_va + 0));
            listener_rvec_[1] = u32_to_f32(v.read_u32(orient_va + 4));
            listener_rvec_[2] = u32_to_f32(v.read_u32(orient_va + 8));
        }
        v.ret_cdecl(0);
    });

    // 0x00544680: snd_pc_file_exists(filename) -> always true so sounds.tbl registers all enum slots cleanly
    vm.hook_guest_address(0x00544680u, "ohaudio_snd_pc_file_exists", [](rf::vm::RfVm& v, uint32_t) {
        v.ret_cdecl(1);
    });

    // 0x00543760: snd_pc_load_hint(int handle, bool skip_data, bool is_btz) -> sets ds_snd_id & returns handle
    vm.hook_guest_address(0x00543760u, "ohaudio_snd_pc_load_hint", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        bool skip_data = (v.stack_arg(1) & 0xFFu) != 0;
        if (handle >= 0 && handle < kMaxSounds) {
            uint32_t snd_va = kAddrSoundsArray + static_cast<uint32_t>(handle) * kSoundStride;
            v.write_u32(snd_va + 0x30u, static_cast<uint32_t>(handle)); // ds_snd_id
            if (!skip_data) {
                load_sound_by_handle(v, handle);
            }
        }
        v.ret_cdecl(static_cast<uint32_t>(handle));
    });

    // 0x005439D0: snd_pc_play(int handle, float vol_scale, float pan, float unused, bool is_final_vol)
    vm.hook_guest_address(0x005439D0u, "ohaudio_snd_pc_play", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        float vol = u32_to_f32(v.stack_arg(1));
        float pan = u32_to_f32(v.stack_arg(2));
        bool is_final_vol = (v.stack_arg(4) & 0xFFu) != 0;
        int sig = start_voice(v, handle, vol, pan, false, is_final_vol);
        v.ret_cdecl(static_cast<uint32_t>(sig));
    });

    // 0x00543A80: snd_pc_play_looping(int handle, float vol, float pan, float unused, bool skip_scale)
    vm.hook_guest_address(0x00543A80u, "ohaudio_snd_pc_play_looping", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        float vol = u32_to_f32(v.stack_arg(1));
        float pan = u32_to_f32(v.stack_arg(2));
        bool skip_scale = (v.stack_arg(4) & 0xFFu) != 0;
        int sig = start_voice(v, handle, vol, pan, true, skip_scale);
        v.ret_cdecl(static_cast<uint32_t>(sig));
    });

    // 0x00543B10: snd_pc_play_music(int handle, float vol, float unused) -> one-shot stream (dialogs/music)
    vm.hook_guest_address(0x00543B10u, "ohaudio_snd_pc_play_music", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        float vol = u32_to_f32(v.stack_arg(1));
        if (vol <= 0.0f) vol = 1.0f;
        int sig = start_voice(v, handle, vol, 0.0f, false, false);
        v.ret_cdecl(static_cast<uint32_t>(sig));
    });

    // 0x00543B90: snd_pc_play_music_looping(int handle, float vol, float unused) -> looping music/stream
    vm.hook_guest_address(0x00543B90u, "ohaudio_snd_pc_play_music_looping", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        float vol = u32_to_f32(v.stack_arg(1));
        if (vol <= 0.0f) vol = 1.0f;
        int sig = start_voice(v, handle, vol, 0.0f, true, false);
        v.ret_cdecl(static_cast<uint32_t>(sig));
    });

    // 0x00544180: snd_pc_play_3d(int handle, const Vector3& pos, bool looping, float unused)
    vm.hook_guest_address(0x00544180u, "ohaudio_snd_pc_play_3d", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        uint32_t pos_va = v.stack_arg(1);
        bool looping = (v.stack_arg(2) & 0xFFu) != 0;
        float vol = 1.0f, pan = 0.0f;
        if (pos_va && handle >= 0 && handle < kMaxSounds) {
            uint32_t snd_va = kAddrSoundsArray + static_cast<uint32_t>(handle) * kSoundStride;
            float min_r = u32_to_f32(v.read_u32(snd_va + 0x24));
            float max_r = u32_to_f32(v.read_u32(snd_va + 0x28));
            if (max_r <= min_r + 0.1f) { min_r = 2.0f; max_r = 40.0f; }
            float px = u32_to_f32(v.read_u32(pos_va + 0));
            float py = u32_to_f32(v.read_u32(pos_va + 4));
            float pz = u32_to_f32(v.read_u32(pos_va + 8));
            float dx, dy, dz, rx, ry, rz;
            {
                std::lock_guard<std::mutex> lk(mu_);
                dx = px - listener_pos_[0];
                dy = py - listener_pos_[1];
                dz = pz - listener_pos_[2];
                rx = listener_rvec_[0];
                ry = listener_rvec_[1];
                rz = listener_rvec_[2];
            }
            float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist >= max_r) {
                vol = 0.0f;
            } else if (dist > min_r) {
                vol = 1.0f - (dist - min_r) / (max_r - min_r);
            }
            if (dist > 0.01f) {
                pan = std::clamp((dx * rx + dy * ry + dz * rz) / dist, -1.0f, 1.0f);
            }
        }
        int sig = (vol > 0.01f || looping) ? start_voice(v, handle, vol, pan, looping) : -1;
        v.ret_cdecl(static_cast<uint32_t>(sig));
    });

    // 0x005442B0: snd_pc_stop(int sig)
    vm.hook_guest_address(0x005442B0u, "ohaudio_snd_pc_stop", [this](rf::vm::RfVm& v, uint32_t) {
        stop_voice(static_cast<int>(v.stack_arg(0)));
        v.ret_cdecl(1);
    });

    // 0x005442E0: snd_pc_stop_stream(int sig)
    vm.hook_guest_address(0x005442E0u, "ohaudio_snd_pc_stop_stream", [this](rf::vm::RfVm& v, uint32_t) {
        stop_voice(static_cast<int>(v.stack_arg(0)));
        v.ret_cdecl(0);
    });

    // 0x00544310: snd_pc_stop_all()
    vm.hook_guest_address(0x00544310u, "ohaudio_snd_pc_stop_all", [this](rf::vm::RfVm& v, uint32_t) {
        stop_all_voices();
        v.ret_cdecl(0);
    });

    // 0x00544330: snd_pc_fade_out(int sig, float fade_time)
    vm.hook_guest_address(0x00544330u, "ohaudio_snd_pc_fade_out", [this](rf::vm::RfVm& v, uint32_t) {
        stop_voice(static_cast<int>(v.stack_arg(0)));
        v.ret_cdecl(0);
    });

    // 0x00544360: snd_pc_is_playing(int sig)
    vm.hook_guest_address(0x00544360u, "ohaudio_snd_pc_is_playing", [this](rf::vm::RfVm& v, uint32_t) {
        bool p = is_voice_playing(static_cast<int>(v.stack_arg(0)));
        v.ret_cdecl(p ? 1u : 0u);
    });

    // 0x00544390: snd_pc_set_volume(int sig, float volume)
    vm.hook_guest_address(0x00544390u, "ohaudio_snd_pc_set_volume", [this](rf::vm::RfVm& v, uint32_t) {
        set_voice_volume(static_cast<int>(v.stack_arg(0)), u32_to_f32(v.stack_arg(1)));
        v.ret_cdecl(0);
    });

    // 0x00544450: snd_pc_set_pan(int sig, float pan)
    vm.hook_guest_address(0x00544450u, "ohaudio_snd_pc_set_pan", [this](rf::vm::RfVm& v, uint32_t) {
        set_voice_pan(static_cast<int>(v.stack_arg(0)), u32_to_f32(v.stack_arg(1)));
        v.ret_cdecl(0);
    });

    // 0x005444F0: snd_pc_pause(int sig, bool paused)
    vm.hook_guest_address(0x005444F0u, "ohaudio_snd_pc_pause", [this](rf::vm::RfVm& v, uint32_t) {
        set_voice_paused(static_cast<int>(v.stack_arg(0)), (v.stack_arg(1) & 0xFFu) != 0);
        v.ret_cdecl(0);
    });

    // 0x00544520: snd_pc_is_paused(int sig)
    vm.hook_guest_address(0x00544520u, "ohaudio_snd_pc_is_paused", [this](rf::vm::RfVm& v, uint32_t) {
        v.ret_cdecl(is_voice_paused(static_cast<int>(v.stack_arg(0))) ? 1u : 0u);
    });

    // 0x005445C0: snd_pc_set_group_volume(int group, float vol)
    vm.hook_guest_address(0x005445C0u, "ohaudio_snd_pc_set_group_volume", [](rf::vm::RfVm& v, uint32_t) {
        int grp = static_cast<int>(v.stack_arg(0));
        if (grp >= 0 && grp < 4) {
            v.write_u32(kAddrGroupMasterVol + static_cast<uint32_t>(grp) * 4u, v.stack_arg(1));
        }
        v.ret_cdecl(0);
    });

    // 0x00544750: snd_pc_is_ds3d_enabled() -> false (use 2D stereo panning path)
    vm.hook_guest_address(0x00544750u, "ohaudio_snd_pc_is_ds3d_enabled", [](rf::vm::RfVm& v, uint32_t) {
        v.ret_cdecl(0);
    });

    // 0x00544760: float snd_pc_get_duration(int handle) -> pushes float duration in seconds onto x87 ST(0)!
    vm.hook_guest_address(0x00544760u, "ohaudio_snd_pc_get_duration", [this](rf::vm::RfVm& v, uint32_t) {
        int handle = static_cast<int>(v.stack_arg(0));
        const SoundAsset* asset = load_sound_by_handle(v, handle);
        double dur = asset ? static_cast<double>(asset->duration_sec()) : 0.5;
        if (auto* ctx = static_cast<rf::recomp::CpuCtx*>(v.active_regs())) {
            ctx->fpush(dur);
        }
        v.ret_cdecl(0);
    });
}

} // namespace rf::shims
