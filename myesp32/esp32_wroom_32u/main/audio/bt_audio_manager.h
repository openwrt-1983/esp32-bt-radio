#ifndef _BT_AUDIO_MANAGER_H_
#define _BT_AUDIO_MANAGER_H_

// 经典蓝牙（BR/EDR）A2DP 音频管理，供配网页「蓝牙」页切换（保存到 NVS bt/mode）：
//   mode 0 = 关闭（默认，不初始化协议栈并归还蓝牙预留内存）
//   mode 1 = 蓝牙发射（A2DP Source）：网络电台解码出的 PCM 重采样为 44.1 kHz 立体声发给蓝牙耳机/音箱
// （原 mode 2 蓝牙音箱 / A2DP Sink 已裁掉，NVS 里的旧值归一为 0）
void BtAudioStart();

// 读取 NVS 保存的蓝牙模式（bt/mode，非法值归一为 0）。
int BtAudioSavedMode();

#endif // _BT_AUDIO_MANAGER_H_
