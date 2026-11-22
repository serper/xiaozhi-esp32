#pragma once
// 2K.6c-diag stage 2: forced into the FreeRTOS component ONLY when
// CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS (see main/CMakeLists.txt). No SDK edits. This is exactly the
// 2K.6 hook set (805 s on the device without a scheduler fault). The 2K.6b additions
// (traceTASK_SUSPEND / traceTASK_RESUME / traceTASK_RESUME_FROM_ISR, traceBLOCKING_ON_QUEUE_SEND /
// _PEEK, traceTASK_DELAY_UNTIL) are deliberately absent. Every hook is a call into IRAM code that
// first checks one flag; the TCB/queue fields are read here because these macros expand inside
// tasks.c / queue.c / event_groups.c, where the kernel structures are visible. All of them run
// with xKernelLock (or the queue lock) held and interrupts masked; none calls a FreeRTOS API.
#include "sdkconfig.h"
#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS && !defined(__ASSEMBLER__)
#ifdef __cplusplus
extern "C" {
#endif
void spuc_k6_switch_in(void* tcb, unsigned core, unsigned priority);
void spuc_k6_ready(void* tcb);
void spuc_k6_block(unsigned kind, void* object, unsigned aux);
void spuc_k6_inherit(void* holder, unsigned priority, unsigned mutexes_held);
void spuc_k6_disinherit(void* holder, unsigned priority);
void spuc_k6_take_failed(void* queue, void* holder);
#ifdef __cplusplus
}
#endif
#ifndef SPUC_K6_DECLARATIONS_ONLY  // the adapter only needs the prototypes
#define traceTASK_SWITCHED_IN()                                                   \
    spuc_k6_switch_in((void*)pxCurrentTCBs[portGET_CORE_ID()], portGET_CORE_ID(), \
                      (unsigned)pxCurrentTCBs[portGET_CORE_ID()]->uxPriority)
#define traceMOVED_TASK_TO_READY_STATE(tcb) spuc_k6_ready((void*)(tcb))
#define traceBLOCKING_ON_QUEUE_RECEIVE(queue) spuc_k6_block(3, (void*)(queue), 0)
#define traceEVENT_GROUP_WAIT_BITS_BLOCK(group, bits) \
    spuc_k6_block(4, (void*)(group), (unsigned)((bits) & 0xff))
#define traceTASK_DELAY() spuc_k6_block(5, (void*)0, 0)
#define traceTASK_NOTIFY_TAKE_BLOCK(index) spuc_k6_block(6, (void*)0, (unsigned)(index))
#define traceTASK_NOTIFY_WAIT_BLOCK(index) spuc_k6_block(6, (void*)0, (unsigned)(index))
#define traceTASK_PRIORITY_INHERIT(holder, priority)       \
    spuc_k6_inherit((void*)(holder), (unsigned)(priority), \
                    (unsigned)((TCB_t*)(holder))->uxMutexesHeld)
#define traceTASK_PRIORITY_DISINHERIT(holder, priority) \
    spuc_k6_disinherit((void*)(holder), (unsigned)(priority))
// Only mutexes have a holder (pcHead == NULL marks a mutex in queue.c).
#define traceQUEUE_RECEIVE_FAILED(queue)                                                \
    spuc_k6_take_failed((void*)(queue), ((queue)->pcHead == NULL)                       \
                                            ? (void*)(queue)->u.xSemaphore.xMutexHolder \
                                            : (void*)0)
#endif  // SPUC_K6_DECLARATIONS_ONLY
#endif
