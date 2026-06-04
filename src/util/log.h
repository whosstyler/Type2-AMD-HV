/**
 * @file log.h
 * @brief Debug logging for the hypervisor.
 */
#pragma once

#include <ntddk.h>

#define HV_LOG_TAG      "Vaccine"

#define HvLog(fmt, ...)  \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, \
               "[" HV_LOG_TAG "] " fmt, ##__VA_ARGS__)

#define HvLogInfo(fmt, ...)  \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, \
               "[" HV_LOG_TAG "] " fmt, ##__VA_ARGS__)
