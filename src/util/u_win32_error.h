/* SPDX-License-Identifier: MIT */
#ifndef U_WIN32_ERROR_H
#define U_WIN32_ERROR_H

#include <windows.h>
#include <stdbool.h>
#include <stdint.h>

static inline bool
util_win32_error_is_out_of_memory(DWORD error)
{
   switch (error) {
   case ERROR_NOT_ENOUGH_MEMORY:
   case ERROR_OUTOFMEMORY:
   case ERROR_NO_SYSTEM_RESOURCES:
   case ERROR_NONPAGED_SYSTEM_RESOURCES:
   case ERROR_PAGED_SYSTEM_RESOURCES:
   case ERROR_WORKING_SET_QUOTA:
   case ERROR_PAGEFILE_QUOTA:
   case ERROR_COMMITMENT_LIMIT:
   case ERROR_NOT_ENOUGH_QUOTA:
      return true;
   default:
      return false;
   }
}

/* SDK NTSTATUS_FROM_WIN32 encoding, without mixing ntstatus.h and winnt.h.
 * Zero after a failed Win32 call is an unknown failure, never success. */
static inline LONG
util_win32_error_to_ntstatus(DWORD error)
{
   return (LONG)(error ? UINT32_C(0xc0070000) | (error & 0xffffu) :
                        UINT32_C(0xc0000001)); /* STATUS_UNSUCCESSFUL */
}

static inline bool
util_ntstatus_is_out_of_memory(LONG status)
{
   switch ((uint32_t)status) {
   case UINT32_C(0xc0000007): /* STATUS_PAGEFILE_QUOTA */
   case UINT32_C(0xc0000017): /* STATUS_NO_MEMORY */
   case UINT32_C(0xc0000044): /* STATUS_QUOTA_EXCEEDED */
   case UINT32_C(0xc000009a): /* STATUS_INSUFFICIENT_RESOURCES */
   case UINT32_C(0xc00000a1): /* STATUS_WORKING_SET_QUOTA */
   case UINT32_C(0xc000012c): /* STATUS_PAGEFILE_QUOTA_EXCEEDED */
   case UINT32_C(0xc000012d): /* STATUS_COMMITMENT_LIMIT */
      return true;
   default:
      return false;
   }
}

#endif
