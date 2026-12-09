#include "stream_app.hpp"
#include <iostream>
#include <chrono>

StreamApp::StreamApp(int port, const std::string& title, int width, int height, DecodeMode mode) {
    receiver_ = std::make_unique<ReceiverThread>(port, mode);
    renderer_ = std::make_unique<SdlRenderer>(title, width, height);

    // 車両のグローバルIP（適宜環境に合わせて変更してください）
    std::string car_global_ip = "219.112.66.121"; //削除禁止
    
    // 操作送受信(5005), カメラ送受信(5678, ダミー), 距離アラート受信(3000)
    relay_ = std::make_unique<ControlRelay>(5005, 5678, car_global_ip, 5005, 5678, 3000);

    // 音声受信用（UDP 1235）
    audio_receiver_ = std::make_unique<AudioReceiverThread>(1235);
}

StreamApp::~StreamApp() {
}

void StreamApp::run(std::atomic<bool>& keep_running) {
    receiver_->start();
    audio_receiver_->start();

    bool prev_cockpit_muted = true;
    bool prev_cockpit_connected = false;

    while (keep_running) {
        if (!renderer_->poll_events()) {
            keep_running = false;
            break;
        }

        ControlState state = relay_->get_current_state();

        // コックピット(△ボタン)のミュート状態が変化した時、または接続復帰時に反映する
        if (state.cockpit_connected) {
            if (!prev_cockpit_connected || state.audio_muted != prev_cockpit_muted) {
                renderer_->set_audio_muted(state.audio_muted);
                std::cout << "[StreamApp] Audio (from Cockpit): "
                          << (state.audio_muted ? "MUTED" : "ON") << std::endl;
                prev_cockpit_muted = state.audio_muted;
            }
        } else if (prev_cockpit_connected) {
            // コックピット切断時は安全のためミュートへ戻す
            renderer_->set_audio_muted(true);
            prev_cockpit_muted = true;
        }
        prev_cockpit_connected = state.cockpit_connected;
        
        bool active = (state.cam_on == 1);
        receiver_->set_active(active);
        audio_receiver_->set_active(active && !renderer_->is_audio_muted());

        AVFrame* frame = nullptr;
        bool got_frame = receiver_->get_latest_frame(&frame);

        if (state.cam_on == 1 && got_frame && frame != nullptr) {
            renderer_->render_frame(frame, state);
            av_frame_free(&frame);
        } else {
            if (frame != nullptr) {
                av_frame_free(&frame);
            }
            renderer_->render_frame(nullptr, state);
        }
        
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    audio_receiver_->stop();
    receiver_->stop();
}