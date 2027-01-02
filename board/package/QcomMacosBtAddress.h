// SPDX-License-Identifier: MIT
#pragma once

// Called by the H4 backend after Read_BD_ADDR. Use network byte order on
// the board side, matching the local-mac-address representation in the ADT.
struct qcom_macos_bt_address {
    unsigned char bytes[6];
};
#define QCOM_MACOS_BT_H4_READY _IOW('Q', 1, struct qcom_macos_bt_address)
#define QCOM_MACOS_BT_H4_QUIESCE _IO('Q', 2)
