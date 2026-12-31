#pragma once

// §QUIC-DEFAULT：這台裝置有幾張 MP-QUIC 用得到的網卡（IPv4、不含虛擬網卡與自動私有位址）。
// 只用來決定 MP-QUIC 有沒有意義：只有一條路時它沒有可以切換的對象，也不補包。
// 沒編入 MP-QUIC 的建置回 0。
int countUsableNetPaths();
