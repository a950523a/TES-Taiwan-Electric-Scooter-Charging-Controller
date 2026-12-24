#pragma once
// esphome_svc.h — 讓 Home Assistant 把充電樁認成一台 ESPHome 裝置（TCP 6053 ＋ mDNS）
//
// 一個開關「充電」：握手、預充、充電中 = 開；待機、結束、故障 = 關。
// HA 按開／關 = 按機器上的 START／STOP，走同一個佇列，狀態機照常檢查。
// 設定 esphome_enabled 控制（預設關），改了立即生效，不用重開。
void task_esphome(void *arg);
