/*
--- Functions in this file are copied from FreeRTOS Documentation ---
https://www.freertos.org/a00110.html#configSUPPORT_STATIC_ALLOCATION
*/

#include "FreeRTOS.h"

// Timer service task stack, in words. FreeRTOS takes the size from vApplicationGetTimerTaskMemory() below, so this
// replaces ASF's configTIMER_TASK_STACK_DEPTH (64 words). Static analysis put the timer task's worst case at about
// 330 bytes (its own call chain plus the saved context), more than 64 words; 256 words also leaves room for timer
// callbacks that log, since a printf through RTT alone needs about 400 bytes.
#define TIMER_TASK_STACK_WORDS 256

// Returns statically allocated memory for the idle task
void vApplicationGetIdleTaskMemory(StaticTask_t **ppxIdleTaskTCBBuffer, StackType_t **ppxIdleTaskStackBuffer,
                                   configSTACK_DEPTH_TYPE *puxIdleTaskStackSize_StackDepthType) {
    // Must be static so it doesn't go out of scope when the function ends
    static StaticTask_t xIdleTaskTCB;
    static StackType_t uxIdleTaskStack[configMINIMAL_STACK_SIZE];

    /* Pass out a pointer to the StaticTask_t structure in which the Idle task's
    state will be stored. */
    *ppxIdleTaskTCBBuffer = &xIdleTaskTCB;

    /* Pass out the array that will be used as the Idle task's stack. */
    *ppxIdleTaskStackBuffer = uxIdleTaskStack;

    /* Pass out the size of the array pointed to by *ppxIdleTaskStackBuffer.
    Note that, as the array is necessarily of type StackType_t,
    configMINIMAL_STACK_SIZE is specified in words, not bytes. */
    StackType_t *puxIdleTaskStackSize = (StackType_t *)puxIdleTaskStackSize_StackDepthType;
    *puxIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}
/*-----------------------------------------------------------*/

// Returns statically allocated memory for the timer task
void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTimerTaskTCBBuffer, StackType_t **ppxTimerTaskStackBuffer,
                                    configSTACK_DEPTH_TYPE *puxTimerTaskStackSize_StackDepthType) {
    // Must be static so it doesn't go out of scope when the function ends
    static StaticTask_t xTimerTaskTCB;
    static StackType_t uxTimerTaskStack[TIMER_TASK_STACK_WORDS];

    /* Pass out a pointer to the StaticTask_t structure in which the Timer
    task's state will be stored. */
    *ppxTimerTaskTCBBuffer = &xTimerTaskTCB;

    /* Pass out the array that will be used as the Timer task's stack. */
    *ppxTimerTaskStackBuffer = uxTimerTaskStack;

    /* Pass out the size of the array pointed to by *ppxTimerTaskStackBuffer.
    Note that, as the array is necessarily of type StackType_t,
    TIMER_TASK_STACK_WORDS is specified in words, not bytes. */
    StackType_t *puxTimerTaskStackSize = (StackType_t *)puxTimerTaskStackSize_StackDepthType;
    *puxTimerTaskStackSize = TIMER_TASK_STACK_WORDS;
}