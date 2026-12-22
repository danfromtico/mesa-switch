#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test for the legacy9 surface handle index (tgd3d_legacy9_registry.h).

find_linked() must return exactly what the former list walk returned for every
handle: registered, unregistered, interior, null and foreign. Indexing is best
effort, so a failed allocation must leave lookups correct. The timing lines are
host CPU controls for the list walk the index replaces, not device evidence.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]

program = r'''
#include "tgd3d_legacy9_registry.h"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <random>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static bool g_fail_allocations;
void *operator new(std::size_t size) {
   if (g_fail_allocations) throw std::bad_alloc();
   if (void *p = std::malloc(size ? size : 1)) return p;
   throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

using tgd3d::legacy9::HandleIndex;
using tgd3d::legacy9::find_linked;

/* Large separate allocations with the link near the front, like Surface. */
struct Node { Node *owner = nullptr; Node *next = nullptr; unsigned char payload[1008]; };

/* The lookup every legacy9 DDI used before the index. */
static Node *list_walk(Node *head, const void *handle, uint64_t *visits = nullptr) {
   for (Node *n = head; n; n = n->next) {
      if (visits) ++*visits;
      if (n == handle) return n;
   }
   return nullptr;
}

struct Registry {
   Node *head = nullptr;
   HandleIndex<Node> index;
   void add(Node *n) { n->next = head; head = n; index.insert(n); }          /* register_surface */
   void remove(Node *n) {                                                    /* destroy_resource */
      index.erase(n);
      Node **prev = &head;
      while (*prev != n) prev = &(*prev)->next;
      *prev = n->next;
      n->next = nullptr;
   }
   bool linked(const Node *n) const { for (Node *i = head; i; i = i->next) if (i == n) return true; return false; }
};

int main() {
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   std::mt19937 rng(12345);
   std::vector<std::unique_ptr<Node>> pool;
   for (int i = 0; i < 512; ++i) pool.emplace_back(new Node{});

   /* 1. Differential: random register/unregister, lookups of every kind. */
   {
      Registry r;
      unsigned lookups = 0;
      for (int step = 0; step < 20000; ++step) {
         Node *n = pool[rng() % pool.size()].get();
         if (rng() % 3 == 0) {
            if (r.linked(n)) r.remove(n); else r.add(n);
         }
         Node *probe = pool[rng() % pool.size()].get();
         const void *handles[] = {
            probe, nullptr, reinterpret_cast<unsigned char *>(probe) + 1, &probe->payload[100],
            &r, pool.data(), reinterpret_cast<const void *>(uintptr_t(0x10)),
         };
         for (const void *h : handles) {
            CHECK(find_linked(r.index, r.head, h) == list_walk(r.head, h));
            ++lookups;
         }
         CHECK(r.index.find(probe) == (r.linked(probe) ? probe : nullptr));
      }
      size_t linked = 0;
      for (Node *i = r.head; i; i = i->next) ++linked;
      CHECK(r.index.size() == linked);
      while (r.head) r.remove(r.head);
      CHECK(!r.index.size());
      std::printf("CONTROL differential: %u lookups identical to the list walk\n", lookups);
   }

   /* 2. Registered handles never need the walk: an empty list still finds them. */
   {
      Registry r;
      for (auto &n : pool) r.add(n.get());
      for (auto &n : pool) CHECK(find_linked(r.index, static_cast<Node *>(nullptr), n.get()) == n.get());
      Node outsider{};
      CHECK(!find_linked(r.index, r.head, &outsider));
      while (r.head) r.remove(r.head);
   }

   /* 3. Allocation failure while indexing: creation proceeds, the walk finds it,
    *    erase of an unindexed object is harmless, nothing leaks. */
   {
      Registry r;
      r.add(pool[0].get());
      g_fail_allocations = true;
      unsigned failed = 0;
      for (int i = 1; i < 64; ++i) {
         const size_t before = r.index.size();
         r.add(pool[i].get());
         failed += r.index.size() == before;
      }
      g_fail_allocations = false;
      CHECK(failed > 0);
      for (int i = 0; i < 64; ++i) CHECK(find_linked(r.index, r.head, pool[i].get()) == pool[i].get());
      for (int i = 0; i < 64; i += 2) r.remove(pool[i].get());
      for (int i = 0; i < 64; ++i)
         CHECK(find_linked(r.index, r.head, pool[i].get()) == (i % 2 ? pool[i].get() : nullptr));
      while (r.head) r.remove(r.head);
      CHECK(!r.index.size());
      std::printf("CONTROL allocation failure: %u of 63 registrations left unindexed, all found by the walk\n", failed);
   }

   /* 4. Cost of the lookup the index replaces. Newest-first insertion leaves
    *    long-lived resources (created first) at the tail of the walk. */
   {
      constexpr int count = 4096;
      std::vector<std::unique_ptr<Node>> surfaces;
      Registry r;
      for (int i = 0; i < count; ++i) { surfaces.emplace_back(new Node{}); r.add(surfaces.back().get()); }
      Node *oldest = surfaces.front().get();
      uint64_t visits = 0;
      CHECK(list_walk(r.head, oldest, &visits) == oldest && visits == count);
      constexpr int rounds = 2000;
      volatile uintptr_t sink = 0;
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < rounds; ++i) sink = sink + uintptr_t(list_walk(r.head, surfaces[(i * 7) % 64].get()));
      auto t1 = std::chrono::steady_clock::now();
      for (int i = 0; i < rounds; ++i) sink = sink + uintptr_t(find_linked(r.index, r.head, surfaces[(i * 7) % 64].get()));
      auto t2 = std::chrono::steady_clock::now();
      const double walk = std::chrono::duration<double, std::nano>(t1 - t0).count() / rounds;
      const double indexed = std::chrono::duration<double, std::nano>(t2 - t1).count() / rounds;
      std::printf("CONTROL host lookup of long-lived handles among %d surfaces: list walk %llu nodes/lookup %.0f ns, index %.0f ns\n",
                  count, (unsigned long long)visits, walk, indexed);
      while (r.head) r.remove(r.head);
   }

   /* 5. Device teardown (destroy_device) destroys the list head until empty.
    *    It clears the index first: each lookup still finds the head on the
    *    first node, and no erase shifts the sorted vector. */
   {
      constexpr int count = 4096;
      std::vector<std::unique_ptr<Node>> surfaces;
      for (int i = 0; i < count; ++i) surfaces.emplace_back(new Node{});
      Registry indexed, cleared;
      for (auto &n : surfaces) indexed.add(n.get());
      uint64_t shifted = 0; /* index entries present at each erase: the bound on moved pointers */
      auto t0 = std::chrono::steady_clock::now();
      while (indexed.head) {
         shifted += indexed.index.size();
         CHECK(find_linked(indexed.index, indexed.head, indexed.head) == indexed.head);
         indexed.remove(indexed.head);
      }
      auto t1 = std::chrono::steady_clock::now();
      for (auto &n : surfaces) cleared.add(n.get());
      CHECK(cleared.index.size() == count);
      cleared.index.clear();
      uint64_t clearedShifted = 0, walked = 0;
      auto t2 = std::chrono::steady_clock::now();
      while (cleared.head) {
         clearedShifted += cleared.index.size();
         uint64_t visits = 0;
         CHECK(list_walk(cleared.head, cleared.head, &visits) == cleared.head && visits == 1);
         walked += visits;
         CHECK(find_linked(cleared.index, cleared.head, cleared.head) == cleared.head);
         cleared.remove(cleared.head);
      }
      auto t3 = std::chrono::steady_clock::now();
      CHECK(!cleared.index.size() && clearedShifted == 0 && walked == count);
      std::printf("CONTROL teardown of %d surfaces from the head: index entries at erase %llu with per-surface erase (%.0f us), "
                  "%llu after clear (%.0f us), 1 node walked per lookup\n", count, (unsigned long long)shifted,
                  std::chrono::duration<double, std::micro>(t1 - t0).count(), (unsigned long long)clearedShifted,
                  std::chrono::duration<double, std::micro>(t3 - t2).count());
   }
   std::puts("PASS legacy9 handle index: lookups match the list walk for registered, removed, interior, null and foreign handles; allocation failure stays correct; teardown stays linear");
   return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="tgd3d-legacy9-handle-index-") as temp:
    cpp = Path(temp) / "test.cpp"
    cpp.write_text(program)
    cxx = os.environ.get("CXX", "clang++")
    checked, timed = Path(temp) / "checked", Path(temp) / "timed"
    subprocess.run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-O1",
                    "-I" + str(root), str(cpp), "-o", str(checked)], check=True)
    subprocess.run([str(checked)], check=True, timeout=120)
    subprocess.run([cxx, "-std=c++17", "-O2", "-I" + str(root), str(cpp), "-o", str(timed)], check=True)
    subprocess.run([str(timed)], check=True, timeout=120)
