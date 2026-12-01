// Host stub for fsw/PVDXosV2/src mutexes.h and the FreeRTOS mutex calls uslp.c makes.
// The test is single-threaded on the flight side.
#pragma once
#include "logging.h"
typedef int StaticSemaphore_t;
typedef int *SemaphoreHandle_t;
#define xSemaphoreCreateMutexStatic(buffer) (buffer)
#define lock_mutex(m) ((void)(m))
#define unlock_mutex(m) ((void)(m))
