#pragma once

#include <functional>

// 初始化 WiFi：有保存的账号则尝试连接（最多 15s），失败或没有账号则启动
// 配网热点 ESP32-BT-Radio（手机连热点后访问 192.168.4.1 设置）。
// 返回 true 表示本次已连上路由器。
bool wifi_setup_connect();

// 联网成功回调（无论是开机直连还是配网完成后重连），只应在启动时注册一次。
void wifi_setup_set_connected_cb(std::function<void()> cb);
