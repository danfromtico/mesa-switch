/* SPDX-License-Identifier: MIT
 * Real process-local timer controls; no graphics device or GPU work.
 */
#include "tgd3d_frame_pacing.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <initializer_list>
#include <thread>

using tgd3d::FramePacer;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static uint64_t now()
{
   LARGE_INTEGER value = {};
   CHECK(QueryPerformanceCounter(&value));
   return static_cast<uint64_t>(value.QuadPart);
}

void frame_pacing_contracts()
{
   // Account for the C++ thread runtime's one-time process initialization
   // before comparing timer ownership with the process handle count.
   std::thread warm([] {});
   warm.join();
   wchar_t saved[64] = {};
   const DWORD length = GetEnvironmentVariableW(L"TGD3D_MAX_FPS", saved, ARRAYSIZE(saved));
   CHECK(length < ARRAYSIZE(saved));
   for (const auto *text : {L"", L"0", L"30", L"60", L"1", L"1000"}) {
      unsigned fps = 9999;
      CHECK(FramePacer::parse(text, fps));
      CHECK(fps == (text[0] ? std::wcstoul(text, nullptr, 10) : 0));
   }
   for (const auto *text : {L"-1", L"+30", L"60 ", L" 60", L"1e2", L"1001", L"999999999999999999"}) {
      unsigned fps = 123;
      CHECK(!FramePacer::parse(text, fps) && fps == 123);
   }

   CHECK(SetEnvironmentVariableW(L"TGD3D_MAX_FPS", L"0"));
   DWORD before = 0, after = 0;
   CHECK(GetProcessHandleCount(GetCurrentProcess(), &before));
   {
      FramePacer disabled;
      CHECK(disabled.prepare() == S_OK && disabled.fps() == 0);
      for (unsigned i = 0; i < 100; ++i) {
         uint64_t wait = UINT64_MAX;
         CHECK(disabled.finish(&wait) == S_OK && wait == 0);
      }
   }
   CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);

   CHECK(SetEnvironmentVariableW(L"TGD3D_MAX_FPS", L"invalid"));
   {
      FramePacer invalid;
      uint64_t wait = UINT64_MAX;
      CHECK(invalid.prepare() == E_INVALIDARG);
      CHECK(invalid.finish(&wait) == E_INVALIDARG && wait == 0);
   }
   CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);

   LARGE_INTEGER hz = {};
   CHECK(QueryPerformanceFrequency(&hz) && hz.QuadPart > 0);
   CHECK(SetEnvironmentVariableW(L"TGD3D_MAX_FPS", L"30"));
   {
      FramePacer thirty;
      CHECK(thirty.prepare() == S_OK && thirty.fps() == 30);
      CHECK(SetEnvironmentVariableW(L"TGD3D_MAX_FPS", L"60"));
      FramePacer sixty;
      CHECK(sixty.prepare() == S_OK && sixty.fps() == 60 && thirty.fps() == 30);
      CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && after == before + 2);
      for (auto *pacer : {&thirty, &sixty}) {
         CHECK(pacer->finish() == S_OK);
         const uint64_t begin = now();
         for (unsigned i = 0; i < 4; ++i) CHECK(pacer->finish() == S_OK);
         const double seconds = static_cast<double>(now() - begin) / hz.QuadPart;
         CHECK(seconds >= 4.0 / pacer->fps() - 0.001);
      }
      Sleep(100); // Rendering/suspend gap must not create an unlimited catch-up loop.
      uint64_t waited = UINT64_MAX;
      CHECK(sixty.finish(&waited) == S_OK && waited == 0);
      CHECK(sixty.finish(&waited) == S_OK && waited > 0);
   }
   CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);

   {
      FramePacer shared;
      CHECK(shared.prepare() == S_OK && shared.fps() == 60);
      std::atomic<unsigned> failed{0};
      const uint64_t begin = now();
      auto worker = [&] {
         for (unsigned i = 0; i < 3; ++i)
            if (FAILED(shared.finish())) ++failed;
      };
      std::thread first(worker), second(worker);
      first.join(); second.join();
      CHECK(!failed.load());
      CHECK(static_cast<double>(now() - begin) / hz.QuadPart >= 5.0 / 60 - 0.001);
   }
   // On ARM64 Windows, x86 thread-only and SRW-lock controls can report extra
   // process handles briefly after join. All three pacer timers were
   // observed closed while that unrelated count settled within 2 ms. Allow
   // bounded thread teardown here, then require the same exact handle count.
   const ULONGLONG teardown_deadline = GetTickCount64() + 100;
   do {
      CHECK(GetProcessHandleCount(GetCurrentProcess(), &after));
      if (before == after) break;
      Sleep(1);
   } while (GetTickCount64() < teardown_deadline);
   CHECK(GetProcessHandleCount(GetCurrentProcess(), &after) && before == after);
   CHECK(SetEnvironmentVariableW(L"TGD3D_MAX_FPS", length ? saved : nullptr));
   std::puts("PASS: optional FPS cap 0/30/60, invalid configuration, independent device settings, real timer pacing, long-gap reset, concurrent callers and exact handle teardown (CPU timers only)");
}
