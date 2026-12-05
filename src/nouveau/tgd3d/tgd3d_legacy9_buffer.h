/* SPDX-License-Identifier: MIT */
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace tgd3d::legacy9 {

// Callers validate writes against the CPU store before accumulating this range.
// Clear only after successful creation/upload; a failed GPU operation must retry.
struct BufferUploadState {
   uint32_t first = UINT32_MAX, end = 0;
   uint64_t contentVersion = 0;
   bool ready = false;
   bool dirty() const { return first < end; }
   void written(uint32_t offset, uint32_t bytes) {
      if (!bytes) return;
      ++contentVersion;
      if (offset < first) first = offset;
      if (offset + bytes > end) end = offset + bytes;
   }
   void clean() { first = UINT32_MAX; end = 0; }
};

struct IndexValidationKey {
   uint64_t version, start;
   uint32_t count, size, minimum, vertices, primitive;
   bool operator==(const IndexValidationKey &k) const {
      return version == k.version && start == k.start && count == k.count && size == k.size &&
             minimum == k.minimum && vertices == k.vertices && primitive == k.primitive;
   }
};

struct IndexValidation {
   IndexValidationKey key{}; // No draw can have a zero count.
   bool valid = false, stripCut = false;
};

// Preserve the existing prefix-copy path for large strides, byte-unaligned
// bindings or buffer sizes outside the signed DDI update-box domain.
constexpr bool resident_vertex_range(uint32_t bytes, uint32_t stride, uint64_t offset) {
   return bytes && bytes <= INT32_MAX && offset < bytes && !(offset & 3) &&
          stride <= 2048 && !(stride & 3);
}

constexpr bool resident_index_range(uint32_t bytes, uint32_t size, uint64_t offset) {
   return bytes && bytes <= INT32_MAX && offset < bytes &&
          (size == 2 || size == 4) && offset % size == 0;
}

constexpr bool index_in_range(uint32_t value, uint32_t minimum, uint32_t vertices) {
   return value >= minimum && value - minimum < vertices;
}

// The shared D3D10 backend enables strip restart; D3D9 treats this as a vertex.
constexpr bool index_strip_cut(uint32_t value, uint32_t size) {
   return size == 2 ? value == UINT16_MAX : value == UINT32_MAX;
}

// The caller has checked the byte span. A legacy triangle strip containing
// the native restart value has to gather these vertices and issue a plain draw.
inline IndexValidation scan_index_window(const uint8_t *data, const IndexValidationKey &key, bool triangleStrip) {
   IndexValidation result{key, true, false};
   for (uint32_t i = 0; i < key.count; ++i) {
      uint32_t value = 0;
      std::memcpy(&value, data + size_t(i) * key.size, key.size);
      if (!index_in_range(value, key.minimum, key.vertices)) {
         result.valid = false;
         break;
      }
      result.stripCut |= triangleStrip && index_strip_cut(value, key.size);
   }
   return result;
}

constexpr uint32_t index_batch_count = 256;

// Validate exactly the bytes copied to the GPU. Upload mappings may be
// write-combined, so the CPU only reads the source and the stack snapshot.
inline IndexValidation copy_index_window(uint8_t *dst, const uint8_t *src, const IndexValidationKey &key, bool strip) {
   alignas(uint32_t) uint8_t block[index_batch_count * sizeof(uint32_t)];
   IndexValidation result{key, true, false};
   IndexValidationKey part = key;
   for (uint32_t first = 0; first < key.count; first += part.count) {
      part.count = std::min(index_batch_count, key.count - first);
      const size_t bytes = size_t(part.count) * key.size;
      std::memcpy(block, src, bytes);
      const auto checked = scan_index_window(block, part, strip);
      result.stripCut |= checked.stripCut;
      if (!checked.valid) { result.valid = false; break; }
      std::memcpy(dst, block, bytes);
      src += bytes;
      dst += bytes;
   }
   return result;
}

} // namespace tgd3d::legacy9
