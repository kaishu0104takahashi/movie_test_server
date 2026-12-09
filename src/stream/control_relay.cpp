#include "stream/control_relay.hpp"
#include <iostream>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

ControlRelay::ControlRelay(int local_car_port, int local_cam_port, const std::string& target_ip, int target_car_port, int target_cam_port, int local_dist_port)
    : target_ip_(target_ip), target_car_port_(target_car_port), target_cam_port_(target_cam_port), local_dist_port_(local_dist_port) {
    
    // 起動直後に未受信のまま Connected 表示にならないよう1秒前で初期化
    auto init_time = std::chrono::steady_clock::now() - std::chrono::milliseconds(1000);
    last_cockpit_recv_time_ = init_time;
    last_client_recv_time_ = init_time;

    car_thread_ = std::thread(&ControlRelay::car_relay_loop, this, local_car_port);
    dist_thread_ = std::thread(&ControlRelay::dist_receive_loop, this, local_dist_port);
}

ControlRelay::~ControlRelay() {
    keep_running_ = false;
    if (car_thread_.joinable()) car_thread_.join();
    if (dist_thread_.joinable()) dist_thread_.join();
}

ControlState ControlRelay::get_current_state() {
    std::lock_guard<std::mutex> lock(mtx_);
    
    auto now = std::chrono::steady_clock::now();
    state_.cockpit_connected = (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_cockpit_recv_time_).count() < 1000);
    state_.client_connected = (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_client_recv_time_).count() < 1000);

    // rpi5-client(4G)が途絶している場合は、vehicle側も未接続・アラートクリアとして扱う
    if (!state_.client_connected) {
        state_.vehicle_connected = false;
        state_.distance_alert = 0;
    }

    return state_;
}

void ControlRelay::car_relay_loop(int local_port) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in local_addr{}, target_addr{};
    
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = htons(local_port);
    local_addr.sin_addr.s_addr = INADDR_ANY;
    bind(sock, (struct sockaddr*)&local_addr, sizeof(local_addr));

    // タイムアウト設定 (100ms)
    struct timeval tv = {0, 100000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    target_addr.sin_family = AF_INET;
    target_addr.sin_port = htons(target_car_port_);
    inet_pton(AF_INET, target_ip_.c_str(), &target_addr.sin_addr);

    unsigned char buf[8];
    auto local_last_cockpit_recv_time = std::chrono::steady_clock::now() - std::chrono::milliseconds(1000);
    bool has_received = false;
    bool in_failsafe = false;

    while (keep_running_) {
        // recvが100msでタイムアウトしてループが回り続ける
        ssize_t len = recv(sock, buf, sizeof(buf), 0);
        auto now = std::chrono::steady_clock::now();

        if (len == 8) {
            // buf[5]: bit0=カメラON/OFF, bit1=音声ON(1)/ミュート(0)
            int cam_on = (buf[5] & 0x01) ? 1 : 0;
            bool audio_muted = ((buf[5] & 0x02) == 0);

            // rpi5-client / vehicle 側には従来どおり 0 または 1 のみを転送する
            buf[5] = static_cast<unsigned char>(cam_on);

            // コックピットからの8バイトを車両側(rpi5-client)へ転送
            sendto(sock, buf, len, 0, (struct sockaddr*)&target_addr, sizeof(target_addr));

            local_last_cockpit_recv_time = now;
            if (in_failsafe) {
                std::cout << "[ControlRelay] コックピット通信が復帰しました。" << std::endl;
                in_failsafe = false;
            }
            has_received = true;

            {
                std::lock_guard<std::mutex> lock(mtx_);
                last_cockpit_recv_time_ = now;

                state_.steer = (buf[0] - 126.0f) / 126.0f;
                state_.throttle = (buf[1] - 126.0f) / 126.0f;
                state_.brake = (buf[2] - 126.0f) / 126.0f;
                state_.horn = buf[3];
                state_.cruise_set = buf[4];
                state_.cam_on = cam_on;
                state_.audio_muted = audio_muted;
                state_.cruise_speed_up = buf[6];
                state_.cruise_speed_down = buf[7];
                state_.target_speed = 0; // サーバー側では目標速度を計算しない
            }
        }

        // ==============================================================
        // コックピットの通信切断（1秒以上途絶）を検知した場合のフェールセーフ
        // ※ vehicle側の0.5秒タイムアウト緊急ブレーキを発動させるため、
        //    ダミーパケットは送信せず中継停止＋サーバーUIリセットのみ行う
        // ==============================================================
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - local_last_cockpit_recv_time).count() >= 1000) {
            if (has_received && !in_failsafe) {
                std::cout << "[ControlRelay] コックピット通信途絶(1秒以上)を検知。中継停止・UIリセットへ移行します。" << std::endl;
                in_failsafe = true;
            }

            {
                std::lock_guard<std::mutex> lock(mtx_);
                // サーバー画面のUI表示を安全状態にリセット
                state_.steer = 0.0f;
                state_.throttle = 1.0f;
                state_.brake = 1.0f;
                state_.horn = 0;
                state_.cruise_set = 0;
                state_.cam_on = 0;
                state_.audio_muted = true;
                state_.cruise_speed_up = 0;
                state_.cruise_speed_down = 0;
                state_.target_speed = 0;
            }
        }
    }
    close(sock);
}

void ControlRelay::dist_receive_loop(int local_port) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in local_addr{};
    
    local_addr.sin_family = AF_INET;
    local_addr.sin_port = htons(local_port);
    local_addr.sin_addr.s_addr = INADDR_ANY;
    bind(sock, (struct sockaddr*)&local_addr, sizeof(local_addr));

    struct timeval tv = {0, 100000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    unsigned char buf[1];
    while (keep_running_) {
        ssize_t len = recv(sock, buf, sizeof(buf), 0);
        if (len == 1) {
            std::lock_guard<std::mutex> lock(mtx_);
            // クライアント(rpi5-client)からデータを受信したら現在時刻に更新
            last_client_recv_time_ = std::chrono::steady_clock::now();
            // bit0: 障害物アラート / bit1: client<->vehicle接続状態
            state_.distance_alert = (buf[0] & 0x01) ? 1 : 0;
            state_.vehicle_connected = ((buf[0] & 0x02) != 0);
        }
    }
    close(sock);
}