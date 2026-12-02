/* SPDX-License-Identifier: MIT */
#ifndef WIN_MEMORY_INDEX_H
#define WIN_MEMORY_INDEX_H

#include "util/list.h"
#include "util/rb_tree.h"

#include <assert.h>
#include <stdint.h>

/* An intrusive index of immutable primary BO VAs.  It neither allocates memory
 * nor owns BO references.  The caller must serialize all index operations with
 * the BO-list mutex, publish/unlink with that list, and unlink before freeing
 * storage.  Lookup must acquire a nonzero BO reference before unlocking; an
 * entry waiting for final removal may already have a zero reference count.
 *
 * Windows reserves a distinct primary VA for every BO, including imports of
 * shared backing storage.  Non-overlapping ranges use Mesa's MIT RB tree:
 * insertion, removal and lookup are O(log M).  Keep publication order as well:
 * if an unexpected overlapping/same-address alias is registered, fall back to
 * the old first-published-containing-range rule, rather than changing the
 * selected BO or rejecting an otherwise successful allocation.  This slow
 * compatibility path is O(M), and ends when all non-indexed aliases retire.
 *
 * All range comparisons use subtraction.  Even a synthetic range extending
 * beyond UINT64_MAX has exactly the old point-lookup behavior: it may match
 * addresses >= its start, but never wraps around to low addresses.
 */
enum win_memory_index_state {
   WIN_MEMORY_INDEX_UNLINKED,
   WIN_MEMORY_INDEX_EMPTY,
   WIN_MEMORY_INDEX_TREE,
   WIN_MEMORY_INDEX_OVERLAP,
};

struct win_memory_index_entry {
   struct rb_node node;
   struct list_head link;
   uint64_t address;
   uint64_t size_B;
   enum win_memory_index_state state;
};

struct win_memory_index {
   struct rb_tree tree;
   struct list_head entries;
   size_t overlap_count;
};

static inline void
win_memory_index_init(struct win_memory_index *index)
{
   rb_tree_init(&index->tree);
   list_inithead(&index->entries);
   index->overlap_count = 0;
}

/* Entries must initially be zeroed, and may be reused after removal.  Zero-size
 * entries remain in publication order but cannot match a point or overlap.
 * There is no allocation or failure path; callers need not add OOM rollback.
 */
static inline void
win_memory_index_insert(struct win_memory_index *index,
                        struct win_memory_index_entry *entry,
                        uint64_t address, uint64_t size_B)
{
   assert(entry->state == WIN_MEMORY_INDEX_UNLINKED);
   entry->address = address;
   entry->size_B = size_B;
   list_addtail(&entry->link, &index->entries);
   if (!size_B) {
      entry->state = WIN_MEMORY_INDEX_EMPTY;
      return;
   }

   /* Only tree entries need overlap checks here.  While an omitted alias is
    * still live, overlap_count forces lookup through the entire ordered list,
    * including newly inserted entries that overlap only that omitted alias.
    */
   struct rb_node *parent = NULL;
   struct rb_node *node = index->tree.root;
   bool left = false;
   while (node) {
      struct win_memory_index_entry *other =
         rb_node_data(struct win_memory_index_entry, node, node);
      parent = node;
      left = address < other->address;
      const bool overlaps = left ? other->address - address < size_B :
                                   address - other->address < other->size_B;
      if (overlaps) {
         entry->state = WIN_MEMORY_INDEX_OVERLAP;
         index->overlap_count++;
         return;
      }
      node = left ? node->left : node->right;
   }

   rb_tree_insert_at(&index->tree, parent, &entry->node, left);
   entry->state = WIN_MEMORY_INDEX_TREE;
}

/* Safe for an unpublished entry on construction rollback.  Removal does not
 * promote old overlap entries; leaving them on the compatibility path avoids
 * hidden O(M) rebuilds and does not change which object a lookup selects.
 */
static inline void
win_memory_index_remove(struct win_memory_index *index,
                        struct win_memory_index_entry *entry)
{
   switch (entry->state) {
   case WIN_MEMORY_INDEX_UNLINKED:
      return;
   case WIN_MEMORY_INDEX_TREE:
      rb_tree_remove(&index->tree, &entry->node);
      break;
   case WIN_MEMORY_INDEX_OVERLAP:
      assert(index->overlap_count);
      index->overlap_count--;
      break;
   case WIN_MEMORY_INDEX_EMPTY:
      break;
   }
   list_del(&entry->link);
   entry->state = WIN_MEMORY_INDEX_UNLINKED;
}

/* The returned entry is borrowed.  In particular, neither it nor an offset may
 * be cached beyond the caller's lock without holding the containing BO alive.
 * As in the original list lookup, offset_out is left untouched on a miss.
 */
static inline struct win_memory_index_entry *
win_memory_index_lookup_counted(struct win_memory_index *index, uint64_t address,
                                uint64_t *offset_out, size_t *visited)
{
   if (visited)
      *visited = 0;
   if (index->overlap_count) {
      list_for_each_entry(struct win_memory_index_entry, entry,
                          &index->entries, link) {
         if (visited)
            (*visited)++;
         if (address < entry->address)
            continue;
         const uint64_t offset = address - entry->address;
         if (offset < entry->size_B) {
            if (offset_out)
               *offset_out = offset;
            return entry;
         }
      }
      return NULL;
   }

   struct rb_node *node = index->tree.root;
   while (node) {
      if (visited)
         (*visited)++;
      struct win_memory_index_entry *entry =
         rb_node_data(struct win_memory_index_entry, node, node);
      if (address < entry->address) {
         node = node->left;
      } else {
         const uint64_t offset = address - entry->address;
         if (offset < entry->size_B) {
            if (offset_out)
               *offset_out = offset;
            return entry;
         }
         node = node->right;
      }
   }
   return NULL;
}

/* Inlined production calls discard the optional visit counter. */
static inline struct win_memory_index_entry *
win_memory_index_lookup(struct win_memory_index *index, uint64_t address,
                        uint64_t *offset_out)
{
   return win_memory_index_lookup_counted(index, address, offset_out, NULL);
}

/* Validate the complete request after a successful point lookup.  In
 * particular, do not let addr + bytes wrap, or subtract an out-of-BO offset.
 * A zero-length request is allowed only after the point lookup has succeeded;
 * the one-past-end VA is not a valid point, even for an empty request.
 */
static inline bool
win_memory_range_valid(uint64_t address, uint64_t bytes,
                       uint64_t offset, uint64_t mem_size)
{
   return bytes <= UINT64_MAX - address &&
          offset <= mem_size && bytes <= mem_size - offset;
}

#endif /* WIN_MEMORY_INDEX_H */
