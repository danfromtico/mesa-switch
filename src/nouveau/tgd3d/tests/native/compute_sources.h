/* SPDX-License-Identifier: MIT
 * Runtime-compiled compute controls. Every declared binding affects the output.
 */
#pragma once
static constexpr char compute_produce[] = R"(
cbuffer Params : register(b3) { uint offset; }
cbuffer Factors : register(b13) { float4 factor; }
StructuredBuffer<uint> values : register(t1);
ByteAddressBuffer bytes : register(t2);
Buffer<uint> indices : register(t3);
Texture2D<float4> image : register(t4);
SamplerState linearSampler : register(s3);
RWBuffer<uint> result : register(u1);
RWTexture2D<float4> colors : register(u2);
AppendStructuredBuffer<uint> stream : register(u3);
[numthreads(8,1,1)] void main(uint3 id : SV_DispatchThreadID) {
   uint i = id.x + offset;
   uint x = values[i] + bytes.Load(4*i) + indices[i];
   float4 pixel = image.SampleLevel(linearSampler, float2(id.xy), 0) * factor;
   result[i] = x; colors[id.xy] = pixel; stream.Append(x + uint(pixel.x));
})";
static constexpr char compute_consume[] = R"(
cbuffer Params : register(b3) { uint offset; }
ConsumeStructuredBuffer<uint> stream : register(u0);
StructuredBuffer<uint> values : register(t1);
ByteAddressBuffer bytes : register(t2);
RWBuffer<uint> result : register(u2);
[numthreads(8,1,1)] void main(uint3 id : SV_DispatchThreadID) {
   uint i = id.x + offset;
   result[i] = stream.Consume() + values[i] + bytes.Load(4*i);
})";
static constexpr char compute_downlevel[] = R"(
cbuffer Params : register(b3) { uint offset; }
StructuredBuffer<uint> values : register(t1);
ByteAddressBuffer bytes : register(t2);
RWStructuredBuffer<uint> result : register(u0);
[numthreads(8,1,1)] void main(uint3 id : SV_DispatchThreadID) {
   uint i = id.x + offset;
   result[i] = values[i] + bytes.Load(4*i);
})";
