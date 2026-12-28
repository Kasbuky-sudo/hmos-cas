/* SPDX-License-Identifier: LicenseRef-MITNC-1.1 */
/* Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE */
#ifndef CAS_QRTR_OHOS_SOCKET_H
#define CAS_QRTR_OHOS_SOCKET_H
/* The SDK's Linux UAPI and libc headers both declare sockaddr_storage. */
#define sockaddr_storage cas_sdk_kernel_sockaddr_storage
#include <linux/socket.h>
#undef sockaddr_storage
#include <sys/socket.h>
#ifndef __packed
#define __packed __attribute__((packed))
#endif
#endif
