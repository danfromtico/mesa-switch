/* SPDX-License-Identifier: MIT */
#ifndef TGD3D_FRAME_PACING_H
#define TGD3D_FRAME_PACING_H

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace tgd3d {

/* Optional application pacing, independent of the DXGI synchronization
 * interval. A successful Present is paced before control returns to the
 * application, so its own VSync wait is included rather than added again.
 * No timer, clock query or sleep is needed after the disabled fast path
 * has read the process setting once. */
class FramePacer {
   std::atomic<bool> ready{false};
   SRWLOCK lock = SRWLOCK_INIT;
   HANDLE timer = nullptr;
   unsigned limit = 0;
   HRESULT initialization = S_OK;
   uint64_t frequency = 0, period = 0, deadline = 0;

   static HRESULT last_error()
   {
      const DWORD error = GetLastError();
      return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
   }

   HRESULT initialize_locked()
   {
      wchar_t value[16] = {};
      const DWORD length = GetEnvironmentVariableW(L"TGD3D_MAX_FPS", value, ARRAYSIZE(value));
      if (length >= ARRAYSIZE(value) || !parse(value, limit)) return E_INVALIDARG;
      if (!limit) return S_OK;
      LARGE_INTEGER hz = {};
      if (!QueryPerformanceFrequency(&hz) || hz.QuadPart <= 0) return E_FAIL;
      frequency = static_cast<uint64_t>(hz.QuadPart);
      period = (frequency + limit - 1) / limit;
      /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803+. The paired
       * Windows target supports this; failure must not silently uncap it. */
      timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002,
                                    TIMER_MODIFY_STATE | SYNCHRONIZE);
      return timer ? S_OK : last_error();
   }

   HRESULT finish_locked(uint64_t *wait_ns)
   {
      LARGE_INTEGER tick = {};
      if (!QueryPerformanceCounter(&tick) || tick.QuadPart < 0) return E_FAIL;
      uint64_t now = static_cast<uint64_t>(tick.QuadPart);
      const uint64_t begin = now;
      while (deadline && now < deadline) {
         const uint64_t delay = static_cast<uint64_t>(std::ceil(
            static_cast<double>(deadline - now) * 10000000.0 / frequency));
         LARGE_INTEGER due = {};
         due.QuadPart = -static_cast<LONGLONG>(delay ? delay : 1);
         if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return last_error();
         const DWORD timeout = static_cast<DWORD>((delay + 9999) / 10000 + 1000);
         const DWORD result = WaitForSingleObject(timer, timeout);
         if (result != WAIT_OBJECT_0)
            return result == WAIT_FAILED ? last_error() : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
         if (!QueryPerformanceCounter(&tick) || tick.QuadPart < 0 ||
             static_cast<uint64_t>(tick.QuadPart) < now) return E_FAIL;
         now = static_cast<uint64_t>(tick.QuadPart);
      }
      /* Retain the phase after a small timer overshoot. A long rendering
       * stall or suspend starts a fresh period instead of a catch-up burst. */
      if (!deadline || now - deadline >= period) deadline = now;
      if (deadline > UINT64_MAX - period) return E_FAIL;
      deadline += period;
      if (wait_ns)
         *wait_ns = static_cast<uint64_t>(static_cast<double>(now - begin) * 1000000000.0 / frequency);
      return S_OK;
   }

public:
   FramePacer() = default;
   FramePacer(const FramePacer &) = delete;
   FramePacer &operator=(const FramePacer &) = delete;
   ~FramePacer() { if (timer) CloseHandle(timer); }

   static bool parse(const wchar_t *text, unsigned &fps)
   {
      unsigned value = 0;
      for (const wchar_t *p = text; p && *p; ++p) {
         if (*p < L'0' || *p > L'9') return false;
         value = value * 10 + static_cast<unsigned>(*p - L'0');
         if (value > 1000) return false;
      }
      fps = value;
      return true;
   }

   HRESULT prepare()
   {
      if (ready.load(std::memory_order_acquire)) return initialization;
      AcquireSRWLockExclusive(&lock);
      if (!ready.load(std::memory_order_relaxed)) {
         initialization = initialize_locked();
         ready.store(true, std::memory_order_release);
      }
      ReleaseSRWLockExclusive(&lock);
      return initialization;
   }

   unsigned fps() const { return ready.load(std::memory_order_acquire) ? limit : 0; }

   HRESULT finish(uint64_t *wait_ns = nullptr)
   {
      if (wait_ns) *wait_ns = 0;
      const HRESULT hr = prepare();
      if (FAILED(hr) || !limit) return hr;
      AcquireSRWLockExclusive(&lock);
      const HRESULT result = finish_locked(wait_ns);
      ReleaseSRWLockExclusive(&lock);
      return result;
   }
};

}
#endif
