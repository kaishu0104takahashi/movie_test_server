#ifndef AUDIO_RECEIVER_THREAD_HPP_
#define AUDIO_RECEIVER_THREAD_HPP_

#include <thread>
#include <atomic>

class AudioReceiverThread {
public:
    explicit AudioReceiverThread(int port);
    ~AudioReceiverThread();

    AudioReceiverThread(const AudioReceiverThread&) = delete;
    AudioReceiverThread& operator=(const AudioReceiverThread&) = delete;

    void start();
    void stop();
    void set_active(bool active);

private:
    int port_;
    std::thread worker_;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> active_{false};

    void thread_loop();
};

#endif