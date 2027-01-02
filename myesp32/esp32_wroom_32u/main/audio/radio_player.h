#ifndef RADIO_PLAYER_H
#define RADIO_PLAYER_H

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// 网络电台调度器：格式检测 + 任务管理 + 共享输出（音量/下混/重采样/I2S）。
// 解码逻辑在各格式模块（m3u8_player / mp3_player / m4a_player），互不干扰。
class RadioPlayer {
public:
    static RadioPlayer& GetInstance();

    void Play(const std::string& name, const std::string& url);
    void Pause();
    void Resume();
    void Stop();
    bool IsPaused() const { return paused_.load(); }
    bool IsStopped(unsigned generation) const;

    // 供各格式模块调用的停止检查
    bool CheckStopped(unsigned generation) const;

private:
    RadioPlayer();
    void Run(unsigned generation, const std::string& name, std::string url);

    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> paused_{false};
    std::atomic<unsigned> generation_{0};
    TaskHandle_t active_task_ = nullptr;          // 当前 radio_play 任务句柄
    SemaphoreHandle_t task_exited_sem_ = nullptr; // 旧任务释放完资源后置位，供切流等待
};

// 全局停止检查函数（供模块调用）
bool RadioPlayer_IsStopped(unsigned generation);

// 播放起步储备块：按"播放"的那一刻要一次性分配约 20KB（PCM 抖动缓冲 + 解码/输出
// 两个任务栈 + http client），实测会把内部堆从 20KB 直接打到 568B，连蓝牙协议栈
// 152B 的小分配都失败，于是 SBC 断帧、wifi 丢包。
// 做法：开机堆还很完整时先扣住一块连续内存，开播瞬间归还给它，停播后再补回去。
// 总量不变，但保证开播那一下一定能拿到连续块。
namespace radio_play_reserve {
void Reserve();        // 开机尽早调用（蓝牙栈起来之前，此时堆最完整）
void ReleaseOnce();    // 播放开始处调用：把储备块还给堆
void RestoreIfIdle();  // 停止播放后调用：补回储备块，供下次播放使用
}  // namespace radio_play_reserve

#endif
