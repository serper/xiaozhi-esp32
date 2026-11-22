#pragma once
// Forced into the FreeRTOS C component ONLY for the diagnostic profile. No SDK edits.
#include "sdkconfig.h"
#if CONFIG_SPUC_SCHED_DIAGNOSTICS && !defined(__ASSEMBLER__)
#ifdef __cplusplus
extern "C" {
#endif
void spuc_sched_switch(void* task, unsigned core, int in);
void spuc_sched_ready(void* task);
void spuc_sched_deleted(void* task);
void spuc_sched_created(void* task, const char* name);
#ifdef __cplusplus
}
#endif
#define traceTASK_SWITCHED_IN() \
    spuc_sched_switch((void*)pxCurrentTCBs[portGET_CORE_ID()], portGET_CORE_ID(), 1)
#define traceTASK_SWITCHED_OUT() \
    spuc_sched_switch((void*)pxCurrentTCBs[portGET_CORE_ID()], portGET_CORE_ID(), 0)
#define traceTASK_CREATE(tcb) spuc_sched_created((void*)(tcb), (tcb)->pcTaskName)
#define traceTASK_DELETE(tcb) spuc_sched_deleted((void*)(tcb))
#define traceMOVED_TASK_TO_READY_STATE(tcb) spuc_sched_ready((void*)(tcb))
#endif
