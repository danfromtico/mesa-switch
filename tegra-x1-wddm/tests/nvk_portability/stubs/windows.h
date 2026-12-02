/* SPDX-License-Identifier: MIT
 * CPU-test API types only. Never used by a target DLL build. */
#ifndef NVK_PORTABILITY_TEST_WINDOWS_H
#define NVK_PORTABILITY_TEST_WINDOWS_H
#include <stdint.h>
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef unsigned UINT;
typedef void *HANDLE;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define MAX_PATH 260
#define ERROR_SUCCESS 0
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_OUTOFMEMORY 14
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NO_SYSTEM_RESOURCES 1450
#define ERROR_NONPAGED_SYSTEM_RESOURCES 1451
#define ERROR_PAGED_SYSTEM_RESOURCES 1452
#define ERROR_WORKING_SET_QUOTA 1453
#define ERROR_PAGEFILE_QUOTA 1454
#define ERROR_COMMITMENT_LIMIT 1455
#define ERROR_NOT_ENOUGH_QUOTA 1816
#define INFINITE UINT32_MAX
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 258
#define WAIT_FAILED UINT32_MAX
#define LOCKFILE_FAIL_IMMEDIATELY 1
#define LOCKFILE_EXCLUSIVE_LOCK 2
DWORD GetLastError(void);
void SetLastError(DWORD);
DWORD GetTempPath(DWORD, char *);
UINT GetTempFileName(const char *, const char *, UINT, char *);
#endif
