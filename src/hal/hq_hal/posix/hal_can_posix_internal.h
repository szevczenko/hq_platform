/**
 * @file hal_can_posix_internal.h
 * @brief Internal contract between the POSIX CAN dispatcher and its backends
 *
 * Private to src/hal/hq_hal/posix. hal_can_posix.c validates arguments,
 * keeps one slot per controller and forwards to one of two backends through
 * this table: the in-process virtual bus (hal_can_loopback.c) and Linux
 * SocketCAN (hal_can_socketcan.c).
 *
 * Every call receives only arguments the dispatcher already validated. The
 * dispatcher guarantees that open() and close() never overlap another call on
 * the same context; close() is preceded by wake() so a blocked receive()
 * returns #HAL_ERR_NOT_INITIALIZED first.
 */

#ifndef HAL_CAN_POSIX_INTERNAL_H
#define HAL_CAN_POSIX_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "../hal_can_backend.h"

extern const hal_can_backend_ops_t hal_can_loopback_ops;
extern const hal_can_backend_ops_t hal_can_socketcan_ops;

#endif /* HAL_CAN_POSIX_INTERNAL_H */
