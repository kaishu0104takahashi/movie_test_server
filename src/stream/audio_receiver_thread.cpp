#include "stream/audio_receiver_thread.hpp"

#include <SDL2/SDL.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

constexpr int kSampleRate = 16000;
constexpr int kChannels = 1;
constexpr size_t kMaxPayloadSamples = 1600;             // 最大100ms分まで許容
constexpr Uint32 kMaxPlaybackQueueBytes = 16000 * 2 * 200 / 1000; // 200ms(6400バイト)超えで遅延リセット

// ITU-T G.711 μ-law デコード (8bit μ-law -> 16bit PCM)
int16_t ulaw_to_linear(uint8_t ulaw_byte) {
    ulaw_byte = static_cast<uint8_t>(~ulaw_byte);
    int sign = (ulaw_byte & 0x80);
    int exponent = (ulaw_byte >> 4) & 0x07;
    int mantissa = ulaw_byte & 0x0F;

    int sample = ((mantissa << 3) + 0x84) << exponent;
    sample -= 0x84;
    return static_cast<int16_t>(sign ? -sample : sample);
}

} // namespace

AudioReceiverThread::AudioReceiverThread(int port) : port_(port) {}

AudioReceiverThread::~AudioReceiverThread() {
    stop();
}

void AudioReceiverThread::start() {
    stop_flag_.store(false);
    worker_ = std::thread(&AudioReceiverThread::thread_loop, this);
}

void AudioReceiverThread::stop() {
    stop_flag_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AudioReceiverThread::set_active(bool active) {
    active_.store(active, std::memory_order_relaxed);
}

void AudioReceiverThread::thread_loop() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        std::cerr << "[音声受信] SDLオーディオ初期化失敗（映像・操縦は継続）: "
                  << SDL_GetError() << std::endl;
        return;
    }

    SDL_AudioSpec want{}, have{};
    want.freq = kSampleRate;
    want.format = AUDIO_S16SYS;
    want.channels = kChannels;
    want.samples = 512; // 約32ms（再生の音切れ軽減用）
    want.callback = nullptr; // SDL_QueueAudio を使用

    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (dev == 0) {
        std::cerr << "[音声受信] 再生デバイスを開けません（映像・操縦は継続）: "
                  << SDL_GetError() << std::endl;
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::cerr << "[音声受信] UDPソケット作成失敗" << std::endl;
        SDL_CloseAudioDevice(dev);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = htons(port_);
    local_addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sock, reinterpret_cast<struct sockaddr*>(&local_addr), sizeof(local_addr)) < 0) {
        std::cerr << "[音声受信] ポート " << port_ << " のbindに失敗しました。" << std::endl;
        close(sock);
        SDL_CloseAudioDevice(dev);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return;
    }

    // 終了時にrecvでブロックし続けないよう100msタイムアウトを設定
    struct timeval tv = {0, 100000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t pkt_buf[4 + kMaxPayloadSamples];
    std::vector<int16_t> pcm_out;
    pcm_out.reserve(kMaxPayloadSamples);

    bool current_active = false;
    bool has_seq = false;
    uint32_t last_seq = 0;

    std::cout << "[音声受信] >>> UDPポート " << port_ << " で待機中 <<<" << std::endl;

    while (!stop_flag_.load(std::memory_order_relaxed)) {
        bool target_active = active_.load(std::memory_order_relaxed);

        if (target_active != current_active) {
            if (target_active) {
                SDL_ClearQueuedAudio(dev);
                SDL_PauseAudioDevice(dev, 0); // 再生開始
                has_seq = false;
            } else {
                SDL_PauseAudioDevice(dev, 1); // 再生停止
                SDL_ClearQueuedAudio(dev);
                has_seq = false;
            }
            current_active = target_active;
        }

        ssize_t len = recv(sock, pkt_buf, sizeof(pkt_buf), 0);
        if (len <= 4) {
            continue;
        }
        if (!current_active) {
            continue;
        }

        uint32_t net_seq = 0;
        std::memcpy(&net_seq, pkt_buf, 4);
        uint32_t seq = ntohl(net_seq);

        // 直近の順序逆転パケットを破棄（送信側再起動時のジャンプは許容）
        if (has_seq) {
            int32_t diff = static_cast<int32_t>(seq - last_seq);
            if (diff <= 0 && diff > -100) {
                continue;
            }
        }
        last_seq = seq;
        has_seq = true;

        size_t sample_count = static_cast<size_t>(len - 4);
        if (sample_count > kMaxPayloadSamples) {
            sample_count = kMaxPayloadSamples;
        }

        pcm_out.resize(sample_count);
        for (size_t i = 0; i < sample_count; ++i) {
            pcm_out[i] = ulaw_to_linear(pkt_buf[4 + i]);
        }

        // 再生キューが200ms以上溜まっていたら古い遅延を破棄して追いつく
        if (SDL_GetQueuedAudioSize(dev) > kMaxPlaybackQueueBytes) {
            SDL_ClearQueuedAudio(dev);
        }

        SDL_QueueAudio(dev, pcm_out.data(),
                       static_cast<Uint32>(sample_count * sizeof(int16_t)));
    }

    SDL_PauseAudioDevice(dev, 1);
    close(sock);
    SDL_CloseAudioDevice(dev);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    std::cout << "[音声受信] --- 音声受信スレッドを終了しました ---" << std::endl;
}