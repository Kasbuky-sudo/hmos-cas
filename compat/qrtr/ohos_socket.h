/* SPDX-License-Identifier: LicenseRef-MITNC-1.0 */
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
