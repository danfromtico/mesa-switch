/* SPDX-License-Identifier: MIT
 * Adapt a compiled DXBC fixture to the shader DDIs used by the Windows runtime.
 */
#pragma once
#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_signature.h"

struct Signature {
   using Entry = D3D11_1DDIARG_SIGNATURE_ENTRY2;
   const UINT *code = nullptr;
   std::vector<Entry> inputs, outputs, patch;
   D3D11_1DDIARG_STAGE_IO_SIGNATURES io{};
   D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES tess{};

   Signature(const UINT *words, size_t count)
   {
      using namespace dxbc_spv;
      dxbc::Container container(words, count * sizeof(UINT));
      CHECK(container);
      auto chunk = container.getCodeChunk();
      CHECK(chunk && chunk.getSize() >= 16 && !(chunk.getSize() % 4));
      code = static_cast<const UINT *>(chunk.getData(8));
      CHECK(code[1] == (chunk.getSize() - 8) / 4);
      auto read = [](util::ByteReader bytes, std::vector<Entry> &out) {
         if (!bytes) return;
         dxbc::Signature sig(bytes);
         CHECK(sig);
         for (const auto &e : sig) {
            Entry item{};
            auto sv = dxbc::resolveSignatureSysval(e.getSystemValue(), e.getSemanticIndex());
            CHECK(sv);
            item.SystemValue = static_cast<D3D10_SB_NAME>(*sv);
            item.Register = e.getRegisterIndex();
            item.Mask = static_cast<BYTE>(e.getComponentMask());
            item.Stream = static_cast<BYTE>(e.getStreamIndex());
            using T = ir::ScalarType;
            switch (e.getScalarType()) {
            case T::eF32: item.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32; break;
            case T::eI32: item.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_SINT32; break;
            case T::eU32: case T::eBool: item.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_UINT32; break;
            default: CHECK(false);
            }
            switch (e.getRawScalarType()) {
            case T::eMinF16: item.MinPrecision = D3D11_SB_OPERAND_MIN_PRECISION_FLOAT_16; break;
            case T::eMinI16: item.MinPrecision = D3D11_SB_OPERAND_MIN_PRECISION_SINT_16; break;
            case T::eMinU16: item.MinPrecision = D3D11_SB_OPERAND_MIN_PRECISION_UINT_16; break;
            default: break;
            }
            out.push_back(item);
         }
      };
      read(container.getInputSignatureChunk(), inputs);
      read(container.getOutputSignatureChunk(), outputs);
      read(container.getPatchConstantSignatureChunk(), patch);
      tess.pInputSignature = io.pInputSignature = inputs.data();
      tess.NumInputSignatureEntries = io.NumInputSignatureEntries = static_cast<UINT>(inputs.size());
      tess.pOutputSignature = io.pOutputSignature = outputs.data();
      tess.NumOutputSignatureEntries = io.NumOutputSignatureEntries = static_cast<UINT>(outputs.size());
      tess.pPatchConstantSignature = patch.data();
      tess.NumPatchConstantSignatureEntries = static_cast<UINT>(patch.size());
   }
};
