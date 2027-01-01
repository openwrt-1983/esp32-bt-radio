#ifndef _BT_AUDIO_MANAGER_H_
#define _BT_AUDIO_MANAGER_H_

// 经典蓝牙（BR/EDR）A2DP 音频管理，供配网页「蓝牙」页切换（保存到 NVS bt/mode）：
//   mode 0 = 关闭（默认，不初始化协议栈并归还蓝牙预留内存）
//   mode 1 = 蓝牙发射（A2DP Source）：网络电台解码出的 PCM 重采样为 44.1 kHz 立体声发给蓝牙耳机/音箱
//   mode 2 = 蓝牙音箱（A2DP Sink）：纯蓝牙独立模式，手机/电脑连本机，PCM 重采样到 48 kHz 立体声经 MAX98357A 播放
void BtAudioStart();

// 读取 NVS 保存的蓝牙模式（bt/mode，非法值归一为 0）。
int BtAudioSavedMode();

// 纯蓝牙模式（mode 2）入口：初始化蓝牙音箱并进入不返回的状态循环；长按 BOOT 键 3 秒写回 mode 0 重启。
void BtAudioRunStandalone();

#endif // _BT_AUDIO_MANAGER_H_
