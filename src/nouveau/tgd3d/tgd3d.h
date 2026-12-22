/* SPDX-License-Identifier: MIT
 *
 * tgd3d: Direct3D 10 WDDM user-mode driver that renders with Vulkan (NVK on
 * Tegra GM20B). There is no Gallium, Zink or software rasterizer in this
 * driver: every DDI call maps onto Vulkan commands for one VkDevice.
 */
#ifndef TGD3D_H
#define TGD3D_H

#include <windows.h>
#include <winddk_compat.h>
#define D3D10DDI_MINOR_HEADER_VERSION 2
/* d3d10umddi.h defines D3D10.x constants as globals; d3d10_1.h avoids the
 * duplicate definitions. */
#include <d3d10_1.h>
#include <d3d10umddi.h>

#include "tgd3d_vk.h"
#include "tgd3d_trace.h"
#include "tgd3d_frame_pacing.h"
#include "nouveau/vulkan/nvkmd/windows/adapter_abi.h"
#include "nouveau/vulkan/nvkmd/windows/shared_resource_abi.h"
#include "vulkan/util/vk_wsi_win32_runtime.h"

#include <list>
#include <memory>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace tgd3d {

namespace legacy9 { class ShaderSource; }

struct Device;
struct Resource;
struct View;
struct Shader;
struct ShaderProgram;
struct ShaderProgramRequest;
struct RuntimeResource;
struct RuntimeQueueState;
struct VideoSession;

/* The runtime owns only this slot. GPU state can outlive a failed final
 * quiesce, while the runtime can immediately reuse its private DDI bytes. */
struct DeviceSlot { Device *state; };

/* ------------------------------------------------------------------ */
/* Adapter                                                             */

struct Adapter {
   SRWLOCK teardownLock = SRWLOCK_INIT;
   Device *undrainedDevices = nullptr;
   Adapter *nextUndrained = nullptr;
   HMODULE umdReference = nullptr;
   HANDLE hRTAdapter = nullptr;
   const D3DDDI_ADAPTERCALLBACKS *callbacks = nullptr;
   tg_gpu_adapter_info info = {};
   uint64_t luid = 0;
   bool videoEnabled = false;
   bool desktopMpo3Ddi = false;
   std::vector<uint8_t> videoFirmware;
   VulkanAdapter vk;
};

HRESULT open_native_adapter(HANDLE, const D3DDDI_ADAPTERCALLBACKS *, Adapter **);
HRESULT close_native_adapter(Adapter *);
constexpr UINT D3D9_RUNTIME_INTERFACE = 9;
// d3d10umddi.h reserves value 6 for legacy triangle fans. Used only by legacy9;
// it is not an additional public D3D10/11 primitive topology.
constexpr auto legacy_triangle_fan = D3D10_DDI_PRIMITIVE_TOPOLOGY(6);
// Private legacy lines select Bresenham rasterization and never strip-cut.
constexpr auto legacy_line_list = D3D10_DDI_PRIMITIVE_TOPOLOGY(7);
constexpr auto legacy_line_strip = D3D10_DDI_PRIMITIVE_TOPOLOGY(8);
HRESULT legacy9_create_device(Adapter *adapter, D3DDDIARG_CREATEDEVICE *args);
UINT native_pipeline_levels(const Adapter *adapter);
void adapter_fill_queries(D3D10_2DDI_ADAPTERFUNCS *table);

/* ------------------------------------------------------------------ */
/* Formats                                                             */

enum FormatFlags : uint16_t {
   FMT_TYPELESS = 1 << 0,
   FMT_DEPTH = 1 << 1,
   FMT_STENCIL = 1 << 2,
   FMT_BC = 1 << 3,
   FMT_SRGB = 1 << 4,
   FMT_UINT = 1 << 5,
   FMT_SINT = 1 << 6,
   FMT_ALPHA_ONE = 1 << 7,     /* X8: alpha reads one and is never written */
   FMT_R_AS_ALPHA = 1 << 8,    /* A8 stored as R8 when VK_FORMAT_A8_UNORM is absent */
   FMT_NO_VIEW = 1 << 9,       /* creation only (XR_BIAS) */
   FMT_NV12 = 1 << 10,        /* linear Y plus interleaved UV; no ordinary image view */
};

struct FormatInfo {
   VkFormat vk;           /* format of a view/typed resource */
   VkFormat depth;        /* format when the resource is a depth-stencil target */
   uint8_t bytes;         /* bytes per texel, or per 4x4 block for BC */
   uint16_t flags;
   uint8_t family;        /* typeless family id; views must stay inside it */
};

const FormatInfo *format_info(DXGI_FORMAT format);
/* Resource image format for a D3D resource format and bind flags. */
VkFormat resource_vk_format(const Device *dev, DXGI_FORMAT format, UINT bind);
VkSampleCountFlags resource_sample_counts(Device *dev, DXGI_FORMAT format, UINT bind);
/* View format and aspect of `view` on a resource created with `resource`. */
bool view_vk_format(const Device *dev, DXGI_FORMAT resource, UINT bind, DXGI_FORMAT view,
                    VkFormat *format, VkImageAspectFlags *aspect, VkComponentMapping *swizzle);
VkFormat vertex_vk_format(DXGI_FORMAT format);
uint32_t format_numeric_class(DXGI_FORMAT format); /* 0 float/norm, 1 uint, 2 sint */

/* ------------------------------------------------------------------ */
/* Host-visible suballocation                                           */

struct Resource;
struct Chunk {
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   RuntimeResource *runtime = nullptr; // dedicated application backing, modern DDI only
   uint8_t *cpu = nullptr;
   VkDeviceSize size = 0;
   VkDeviceSize used = 0;
   uint32_t live = 0;       /* slices held by a resource or by unfinished GPU work */
   uint32_t videoWrites = 0; /* decoder Begin/End holds CPU mapping and residency */
   uint32_t unqueuedDeferred = 0; /* deferred-slice OOM fallback while still in flight */
   uint64_t unqueuedSeq = 0;
   bool dedicated = false;
   Resource *reuseOwner = nullptr; /* never transfer application backing to another owner */
   Chunk *reuseNext = nullptr;
   VkDeviceSize reuseCharge = 0;
   bool cached = false;
};

struct Slice {
   Chunk *chunk = nullptr;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
   explicit operator bool() const { return chunk != nullptr; }
   uint8_t *cpu() const { return chunk->cpu + offset; }
   VkBuffer buffer() const { return chunk->buffer; }
};

/* ------------------------------------------------------------------ */
/* Resources                                                           */

enum class ResKind : uint8_t {
   Buffer,
   Image,
   Staging,   /* CPU-accessible texture: texels live in a host-visible slice */
};

/* Everything that DXGI identity rotation moves between two resources. */
struct ImageStorage {
   VkImage image = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   RuntimeResource *runtime = nullptr;   /* runtime-owned WDDM allocation */
   uint32_t writtenAllocation = 0;      /* same backing, NVK submitting device's handle */
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
   bool win32ColorTarget = false;        /* explicit-pitch NVK image with a tiled color shadow */
   bool layoutReady = false;
   bool preinitialized = false;          /* imported contents must survive the first use */
   bool externalShared = false;         /* optimal runtime-owned shared image */
   uint64_t acquireSeq = 0;             /* ownership acquired for this command sequence */
   uint64_t lastUse = 0;                 /* submit sequence of the last GPU use */
   uint64_t writeSerial = 0;             /* barrier bookkeeping */
   struct BlitView {
      VkImageView handle = VK_NULL_HANDLE;
      VkFormat format = VK_FORMAT_UNDEFINED;
      UINT mip = 0, layer = 0;
      bool sampled = false;
   } blitViews[4];                        /* follows backing across identity rotation */
};

struct SubLayout {
   VkDeviceSize offset;
   uint32_t rowPitch, depthPitch;
   uint32_t width, height, depth;
};

struct MapState {
   bool mapped = false;
   bool write = false;
   Slice upload;     /* dynamic texture upload storage */
};

struct Resource {
   Device *dev = nullptr;
   Resource *next = nullptr;           /* device-owned list; no allocation on creation */
   D3D10DDI_HRTRESOURCE hRT = {};
   D3D10DDIRESOURCE_TYPE dim = D3D10DDIRESOURCE_BUFFER;
   UINT usage = 0, bind = 0, mapFlags = 0, misc = 0, structureStride = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT mips = 1, arraySize = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool centeredSamples = false;
   UINT width = 0, height = 1, depth = 1;
   ResKind kind = ResKind::Buffer;
   bool primary = false;
   bool opened = false;
   bool tiledShared = false;
   bool bufferMapped = false;

   /* Buffer and staging storage. Renamed on discard; never written while the
    * previous contents are still referenced by recorded or queued commands. */
   Slice slice;
   Slice soCounter;                   /* byte cursor shared by SO append and DrawAuto */
   uint64_t soCounterLastUse = 0;
   UINT soVertexStride = 0;
   VkDeviceSize size = 0;
   uint64_t sliceLastUse = 0;
   uint64_t sliceLastWrite = 0;   /* last GPU write into the slice (staging readback) */
   Chunk *idleSlices = nullptr; /* completed private dynamic-buffer backing, same hRT owner */
   uint32_t idleSliceCount = 0;

   /* Image storage. */
   ImageStorage storage;
   VkFormat vkFormat = VK_FORMAT_UNDEFINED;
   VkImageAspectFlags aspects = 0;
   VkImageType imageType = VK_IMAGE_TYPE_2D;
   bool cube = false;
   uint32_t pitch = 0;            /* row pitch of a runtime-owned linear image */

   std::vector<SubLayout> layout; /* staging texel layout per subresource */
   std::vector<MapState> maps;
   View *views = nullptr;

   UINT subresources() const { return mips * arraySize; }
   UINT mipWidth(UINT mip) const { UINT v = width >> mip; return v ? v : 1; }
   UINT mipHeight(UINT mip) const { UINT v = height >> mip; return v ? v : 1; }
   UINT mipDepth(UINT mip) const { UINT v = depth >> mip; return v ? v : 1; }
};

enum class ViewType : uint8_t { SRV, RTV, DSV, UAV };

struct View {
   Device *dev = nullptr;
   Resource *res = nullptr;
   View *next = nullptr;
   ViewType type = ViewType::SRV;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   uint16_t formatFlags = 0;
   UINT dsvFlags = 0;
   VkImageViewCreateInfo info = {};
   /* One Vulkan view per backing image: a flip chain settles after one
    * rotation of every buffer and then creates nothing per frame. */
   struct Entry { VkImage image; VkImageView view; bool arrayed; } cache[6] = {};
   /* Buffer SRV. Recreated when the buffer is renamed. */
   Slice counter;                    /* structured UAV's optional append/consume counter */
   VkBufferView bufferView = VK_NULL_HANDLE;
   VkBuffer bufferViewBuffer = VK_NULL_HANDLE;
   VkDeviceSize bufferViewOffset = 0, bufferOffset = 0, bufferRange = 0;
   VkFormat bufferFormat = VK_FORMAT_UNDEFINED;
   uint32_t width = 0, height = 0, layers = 1, mip = 0;
};

/* ------------------------------------------------------------------ */
/* State objects                                                       */

struct BlendState {
   D3D10_DDI_BLEND_DESC desc;
   VkColorBlendEquationEXT equations[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
   bool usesBlendFactor = false;
   bool logicOpEnabled = false;
   bool dualSource = false;
   bool dualSourceEncoded = false;
   VkLogicOp logicOp = VK_LOGIC_OP_COPY;

   void set_target(UINT index, const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC &target);
};

struct DepthStencilState {
   D3D10_DDI_DEPTH_STENCIL_DESC desc;
   // Immutable creation supplies a v1 packet. Legacy9 keeps version zero.
   // Reference and attachment read-only flags are always applied at draw time.
   nvk_tgd3d_depth_stencil_state encoded{};

   static constexpr nvk_tgd3d_depth_stencil_state encode(const D3D10_DDI_DEPTH_STENCIL_DESC &d)
   {
      const auto compare = [](D3D10_DDI_COMPARISON_FUNC f) -> uint32_t {
         return f >= 1 && f <= 8 ? f - 1 : VK_COMPARE_OP_ALWAYS;
      };
      const auto stencil = [](D3D10_DDI_STENCIL_OP op) -> uint32_t {
         return op >= 1 && op <= 8 ? op - 1 : VK_STENCIL_OP_KEEP;
      };
      const D3D10_DDI_DEPTH_STENCILOP_DESC keep = {
         D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP,
         D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_COMPARISON_ALWAYS};
      const auto &front = d.FrontEnable ? d.FrontFace : keep;
      const auto &back = d.BackEnable ? d.BackFace : keep;
      return {
         NVK_TGD3D_STATE_VERSION, sizeof(nvk_tgd3d_depth_stencil_state), NVK_TGD3D_STATE_DEPTH_STENCIL_BIT,
         d.DepthEnable != 0, d.DepthEnable && d.DepthWriteMask == D3D10_DDI_DEPTH_WRITE_MASK_ALL,
         compare(d.DepthFunc), d.StencilEnable != 0,
         {stencil(front.StencilFailOp), stencil(front.StencilPassOp),
          stencil(front.StencilDepthFailOp), compare(front.StencilFunc)},
         {stencil(back.StencilFailOp), stencil(back.StencilPassOp),
          stencil(back.StencilDepthFailOp), compare(back.StencilFunc)},
         d.StencilReadMask, d.StencilWriteMask, 0,
      };
   }
};

struct RasterizerState {
   D3D10_DDI_RASTERIZER_DESC desc;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool forceSampleCount = false;
   // D3D9 can turn antialiasing off without replacing its multisample buffer.
   bool legacyCenterSamples = false;
   bool legacySmoothLine = false;
   // Legacy9 supplies a floating-point absolute offset. The legacy state
   // setter converts it for the bound depth format; D3D10/11 keeps its INT.
   float depthBiasUnorm = 0.0f;
   bool exactUnormBias = false;
   // A nonzero packet version marks an immutable D3D10/11 template. Legacy9
   // leaves this zero and keeps translating its mutable descriptor when dirty.
   nvk_tgd3d_raster_state encoded{};

   static constexpr nvk_tgd3d_raster_state encode(const D3D10_DDI_RASTERIZER_DESC &d)
   {
      return {
         NVK_TGD3D_STATE_VERSION, sizeof(nvk_tgd3d_raster_state), NVK_TGD3D_STATE_RASTER_BIT,
         static_cast<uint32_t>(d.CullMode == D3D10_DDI_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT :
            d.CullMode == D3D10_DDI_CULL_BACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE),
         // The viewport is flipped; retain D3D's winding interpretation.
         static_cast<uint32_t>(d.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE :
            VK_FRONT_FACE_CLOCKWISE),
         static_cast<uint32_t>(d.FillMode == D3D10_DDI_FILL_WIREFRAME ? VK_POLYGON_MODE_LINE :
            VK_POLYGON_MODE_FILL),
         d.DepthBias != 0 || d.SlopeScaledDepthBias != 0.0f,
         !d.DepthClipEnable, d.DepthClipEnable != 0,
         (float)d.DepthBias, d.DepthBiasClamp, d.SlopeScaledDepthBias,
      };
   }
};

struct Sampler {
   Device *dev;
   VkSampler sampler;
};

struct ElementLayout {
   UINT count;
   uint32_t numericClasses;   /* 0 float, 1 uint, 2 sint; legacy-only 3 supplies W=1 */
   uint32_t registerMask;
   D3D10DDIARG_INPUT_ELEMENT_DESC elements[32];
   // Optional native legacy formats, owned for the lifetime of this layout.
   // Public D3D10/11 layouts continue to use their validated DXGI formats.
   const VkFormat *nativeFormats = nullptr;
   VkFormat vkFormat(UINT index) const {
      return nativeFormats ? nativeFormats[index] : vertex_vk_format(elements[index].Format);
   }
};

enum class QueryState : uint8_t { Idle, Active, Ended };

/* Vulkan queries cannot span render passes, D3D queries can: an active
 * occlusion or statistics query takes one pool slot per render pass and the
 * result is the sum of the slots. */
enum { QUERY_SLOTS = 128 };

/* Older pools a query may keep for reuse once the GPU is done with them.
 * Present keeps two earlier frames queued by default (presentLatency). The
 * device budget bounds pools held by idle queries; beyond it they are freed. */
enum { QUERY_SPARE_POOLS = 2, QUERY_SPARE_POOL_BUDGET = 256 };

struct IndirectInvocations {
   Slice counts;
   UINT groupSize;
};

struct Query {
   Device *dev;
   D3D10DDI_QUERY type;
   UINT misc;
   QueryState state;
   VkQueryPool pool;
   uint64_t seq;          /* submit sequence that must complete before data is ready */
   uint32_t used;         /* slots written since Begin */
   bool inPass;
   uint64_t explicitInvocations = 0;
   std::vector<IndirectInvocations> indirectInvocations;
   std::vector<VkQueryPool> fullPools;
   /* Pools replaced by Begin or timestamp End, oldest first, each with the
    * sequence of its last recorded use. Each keeps its deferred reservation. */
   VkQueryPool spare[QUERY_SPARE_POOLS] = {};
   uint64_t spareSeq[QUERY_SPARE_POOLS] = {};
   uint32_t spareCount = 0;
   /* Only queries with spare pools are linked. Trim needs no allocation. */
   Query *sparePrev = nullptr, *spareNext = nullptr;
   HRESULT error = S_OK;
};

/* ------------------------------------------------------------------ */
/* Shaders                                                             */

struct SoCapture {
   uint8_t reg, mask;
   uint16_t offset;
   bool operator==(const SoCapture &v) const { return reg == v.reg && mask == v.mask && offset == v.offset; }
};

struct StreamOutput {
   std::vector<SoCapture> fields;
   UINT stride = 0;
   bool discardRaster = false;
   bool operator==(const StreamOutput &v) const {
      return stride == v.stride && discardRaster == v.discardRaster && fields == v.fields;
   }
};

struct ShaderVariant {
   uint64_t key;
   VkShaderEXT shader;
   std::shared_ptr<const StreamOutput> capture{};
   ShaderProgram *program = nullptr;
};

/* PS key bits32..35 encode storage samples. Forced1 on an MSRT also needs
 * single-point input coverage, independently of its output sample mask. */
constexpr uint64_t PS_FORCED_SINGLE_COVERAGE_BIT = UINT64_C(1) << 36;

struct ShaderBinding {
   uint32_t binding, slot;
   VkDescriptorType type;
   uint32_t kind;  /* dxbc-spirv resource dimension */
};

struct DescriptorData {
   VkDescriptorBufferInfo buffer{};
   VkDescriptorImageInfo image{};
   VkBufferView texel = VK_NULL_HANDLE;
};

struct Shader {
   Device *dev = nullptr;
   Stage stage = STAGE_VS;
   std::vector<uint32_t> tokens;                     /* SHDR token stream */
   std::shared_ptr<const legacy9::ShaderSource> legacy; /* owned, validated SM1/2/3 snapshot; tokens is empty */
   std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> inputs, outputs, patchConstants;
   std::shared_ptr<const StreamOutput> so;
   bool soPassthrough = false;
   uint64_t tessIoMask = 0;             /* low: per-control-point registers, high: per-patch registers */
   UINT inputControlPoints = 0;
   UINT tessDomain = 0;
   /* Reflection of statically used bindings. */
   uint32_t cbMask = 0;
   uint32_t samplerMask = 0;
   uint32_t srvMask[4] = {};
   uint32_t srvBufferMask[4] = {};
   uint8_t srvKind[D3D_SRV_SLOTS] = {};      /* dxbc_spv::ir::ResourceKind per slot */
   uint64_t uavMask = 0, uavBufferMask = 0;
   uint32_t inputRegisters = 0;     /* VS: v# registers read */
   uint32_t outputRegisters = 0;    /* PS: o# registers written */
   bool reflected = false;
   bool usesTexelBuffers = false;
   UINT groupSize = 0;
   VkDescriptorSetLayout computeSet = VK_NULL_HANDLE;
   VkPipelineLayout computeLayout = VK_NULL_HANDLE;
   std::vector<ShaderBinding> bindings; /* compute descriptors, or graphics UAVs */
   std::vector<ShaderVariant> variants;
   HRESULT error = S_OK;
};

/* ------------------------------------------------------------------ */
/* Device                                                              */

enum Dirty : uint32_t {
   DIRTY_SHADERS = 1u << 0,
   DIRTY_VERTEX_INPUT = 1u << 1,
   DIRTY_VERTEX_BUFFERS = 1u << 2,
   DIRTY_INDEX_BUFFER = 1u << 3,
   DIRTY_TOPOLOGY = 1u << 4,
   DIRTY_RASTERIZER = 1u << 5,
   DIRTY_DEPTH_STENCIL = 1u << 6,
   DIRTY_BLEND = 1u << 7,
   DIRTY_VIEWPORTS = 1u << 8,
   DIRTY_SCISSORS = 1u << 9,
   DIRTY_TEXTURES = 1u << 10,
   DIRTY_TEXEL_BUFFERS = 1u << 11,
   DIRTY_STATIC = 1u << 12,       /* state set once per command buffer */
   DIRTY_GRAPHICS_UAVS = 1u << 13,
   DIRTY_ALL = 0xffffffffu,
};

struct StageBindings {
   Shader *shader = nullptr;
   Resource *cb[D3D_CB_SLOTS] = {};
   VkDeviceSize cbOffset[D3D_CB_SLOTS] = {};
   /* Zero means an empty binding; the legacy DDI supplies a full 64 KiB window. */
   VkDeviceSize cbBytes[D3D_CB_SLOTS] = {};
   View *srv[D3D_SRV_SLOTS] = {};
   Sampler *sampler[D3D_SAMPLER_SLOTS] = {};
   uint32_t cbDirty = 0;
   VkShaderEXT bound = VK_NULL_HANDLE;
};

struct VertexBinding {
   Resource *buffer = nullptr;
   UINT stride = 0, offset = 0;
};

struct PendingClear {
   View *view;
   VkClearValue value;
   VkImageAspectFlags aspects;
};

struct DeferredSlice { Slice slice; uint64_t seq; };

enum class DeferredType : uint8_t {
   Image, Memory, ImageView, BufferView, Sampler, Shader, QueryPool, Runtime, PipelineLayout, SetLayout,
};
struct Deferred {
   DeferredType type;
   uint64_t seq;
   uint64_t handle;
   VkImage image = VK_NULL_HANDLE; /* parent of a deferred ImageView */
};

struct SubmittedCommands {
   VkCommandBuffer cmd;
   uint64_t seq;
   std::vector<VkDescriptorPool> pools;
};

/* Trim notifications can enter from a runtime worker even for a device
 * created with SINGLETHREADED. Keep its cache/resource walk in the same
 * ownership domain as recording. Recursive entry is needed by the DDI11
 * shims, which call the existing DDI10 table on the calling thread. */
struct DeviceDdiMutex {
   CRITICAL_SECTION section;
   unsigned depth = 0;
   unsigned amortizedThread = 0;
   bool amortizedPending = false;
   bool inAmortized = false;
   DeviceDdiMutex() { InitializeCriticalSection(&section); }
   ~DeviceDdiMutex() { DeleteCriticalSection(&section); }
   DeviceDdiMutex(const DeviceDdiMutex &) = delete;
   DeviceDdiMutex &operator=(const DeviceDdiMutex &) = delete;
};

struct FrameCounters {
   uint32_t submits = 0, renderPasses = 0, draws = 0;
   uint32_t sliceAlloc = 0, sliceReuse = 0, chunkCreate = 0, commandBarriers = 0;
   uint32_t vertexBinds = 0, indexBinds = 0;
};

struct VertexBufferBindings {
   VkBuffer buffers[16]{};
   VkDeviceSize offsets[16]{}, sizes[16]{}, strides[16]{};
   uint32_t count = 0;
};

struct FrameStats {
   uint32_t draws = 0, renderPasses = 0;
   uint64_t uploadBytes = 0, copyBytes = 0, readbackBytes = 0;
   uint64_t backpressureNs = 0;
};

struct Device : DeviceSlot {
   Device();
   Device(const Device &) = delete;
   Device &operator=(const Device &) = delete;
   DeviceDdiMutex ddiMutex;
   CONDITION_VARIABLE amortizedCv = CONDITION_VARIABLE_INIT;
   LONG ddiRefs = 1;
   bool destroying = false;
   Device *nextUndrained = nullptr;
   RuntimeResource *parkedImages = nullptr;
   SRWLOCK runtimeOwnersLock = SRWLOCK_INIT;
   RuntimeResource *runtimeOwners = nullptr;
   Adapter *adapter = nullptr;
   D3D10DDI_HRTDEVICE hRTDevice = {};
   D3D10DDI_HRTCORELAYER hRTCoreLayer = {};
   D3DDDI_DEVICECALLBACKS kt = {};
   D3D10DDI_CORELAYER_DEVICECALLBACKS um = {};
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB performAmortizedProcessing = nullptr;
   PFND3DWDDM2_0DDI_CREATECONTEXTVIRTUAL_CB createContextVirtual = nullptr;
   const DXGI_DDI_BASE_CALLBACKS *dxgi = nullptr;
   HANDLE hContext = nullptr;           /* runtime-registered context: sync signals and Present */
   UINT interfaceVersion = 0;
   HRESULT lost = S_OK;
   FramePacer framePacer;
   bool removalOnlyErrors = false; /* Draw and DestroyResource DDI error contract. */
   VideoSession *videoSessions = nullptr; /* includes failed closes retained for retry */

   /* Vulkan */
   VkDevice vkdev = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   VkDeviceApi vk;
   const VulkanCaps *caps = nullptr;
   bool nvk = false;
   /* Each table belongs to this VkDevice lifetime. Only referenced programs
    * are indexed; zero-reference objects wait on the ordinary retire fence. */
   SRWLOCK shaderProgramsLock = SRWLOCK_INIT;
   std::unordered_multimap<uint64_t, ShaderProgram *> shaderPrograms;
   ShaderProgram *retiredShaderPrograms = nullptr;
   bool shaderProgramsClosed = false;
   RuntimeQueueState *runtimeQueue = nullptr;
   wsi_win32_runtime runtimeTransport = {};
   bool runtimeQueueAccepted = false;
   wsi_win32_runtime_fence runtimeFenceOwners[2] = {};
   bool hasA8 = false;                  /* VK_FORMAT_A8_UNORM is usable */
   VkCommandPool cmdPool = VK_NULL_HANDLE;
   VkCommandBuffer cmd = VK_NULL_HANDLE;
   bool cmdHasWork = false;
   bool barrierDedup = true;
   bool workSinceBarrier = true; // Preserve the first dependency in each recording.
   bool rendering = false;
   std::vector<VkCommandBuffer> freeCommands;
   std::list<SubmittedCommands> submittedCommands;
   std::vector<VkDescriptorPool> framePools, freePools;
   /* Immediate-context host scratch only. Descriptor sets/pools retain their
    * existing per-submission ownership; none of these arrays is GPU backing. */
   std::vector<VkWriteDescriptorSet> descriptorWrites;
   std::vector<DescriptorData> shaderDescriptorData;
   std::vector<VkDescriptorImageInfo> descriptorImages;
   std::vector<VkBufferView> descriptorBuffers;
   VkDescriptorSetLayout setLayouts[SET_GRAPHICS_UAV + 1] = {};
   VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
   VkShaderEXT blitVertex[4] = {}, blitFragment = VK_NULL_HANDLE;
   VkPipelineLayout blitPipelineLayout = VK_NULL_HANDLE;
   VkSampler blitPointSampler = VK_NULL_HANDLE;

   /* Queue fence. `submitted` is the value the last vkQueueSubmit2 signals;
    * `gated` is the last value queued as a GPU wait on the runtime context. */
   VkSemaphore fence = VK_NULL_HANDLE;
   VkSemaphore ingress = VK_NULL_HANDLE;
   D3DKMT_HANDLE runtimeIngress = 0;
   uint64_t submitted = 0, completedCache = 0;
   uint64_t presentSeq[4]{};
   unsigned presentCursor = 0, presentLatency = 2;
   bool uncertainSubmit = false; /* a failed QueueSubmit2 may have issued work */
   uint64_t gated = 0;
   D3DKMT_HANDLE runtimeFence = 0;
   const volatile UINT64 *runtimeFenceValue = nullptr;
   D3DKMT_HANDLE pagingQueue = 0, pagingFence = 0;
   const volatile UINT64 *pagingFenceValue = nullptr;

   /* Host-visible storage */
   std::vector<Chunk *> chunks;
   Chunk *currentChunk = nullptr;       // transient and driver-internal uploads
   Chunk *currentStaticChunk = nullptr; // DEFAULT/IMMUTABLE buffer storage
   Chunk *idleChunks = nullptr;
   uint32_t idleChunkCount = 0; // Free pooled chunks, excluding the current reserve.
   Chunk *idleDedicated[29]{}; // Four size classes per doubling, 256 KiB through 32 MiB
   VkDeviceSize idleDedicatedBytes = 0;
   int resourceSliceReusePolicy = -1; /* process-scoped A/B control, read once */
   VkDeviceSize idleResourceSliceBytes = 0, peakResourceSliceBytes = 0;
   uint32_t idleResourceSliceCount = 0, peakResourceSliceCount = 0;
   uint64_t resourceSliceAllocations = 0, resourceSliceReuses = 0;
   std::list<DeferredSlice> deferredSlices;
   std::list<DeferredSlice> freeDeferredSlices;
   size_t liveSlices = 0;
   /* Chunks whose unqueuedDeferred is nonzero. retire() scans dev->chunks only
    * while this is nonzero; otherwise it would visit every chunk per call. */
   size_t unqueuedDeferredChunks = 0;
   std::list<Deferred> deferred;
   std::list<Deferred> freeDeferred;
   size_t deferredReserved = 0;
   bool unqueuedDeferredHandles = false;
   std::vector<View *> views; /* includes views caching rotated swapchain images */
   Resource *resources = nullptr;
   uint64_t periodicTrimSequence = 0;
   std::vector<VkImage> sharedImages; /* acquired this recording; release before submission */
   uint32_t writtenAllocations[16] = {};
   UINT writtenCount = 0;

   /* Bound state */
   StageBindings stage[STAGE_COUNT];
   View *computeUav[D3D_UAV_SLOTS] = {};
   View *graphicsUav[D3D_UAV_SLOTS] = {};
   ElementLayout *inputLayout = nullptr;
   VertexBinding vb[16];
   VertexBufferBindings emittedVB;
   VkBuffer emittedIB = VK_NULL_HANDLE;
   VkDeviceSize emittedIBOffset = 0;
   VkIndexType emittedIBType = VK_INDEX_TYPE_UINT16;
   Resource *soTargets[4] = {};
   Resource *indexBuffer = nullptr;
   DXGI_FORMAT indexFormat = DXGI_FORMAT_R16_UINT;
   UINT indexOffset = 0;
   D3D10_DDI_PRIMITIVE_TOPOLOGY topology = D3D10_DDI_PRIMITIVE_TOPOLOGY_UNDEFINED;
   BlendState *blend = nullptr;
   float blendFactor[4] = {1, 1, 1, 1};
   UINT sampleMask = 0xffffffff;
   DepthStencilState *depthStencil = nullptr;
   UINT stencilRef = 0;
   RasterizerState *rasterizer = nullptr;
   View *rtv[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
   View *dsv = nullptr;
   UINT viewportCount = 0;
   D3D10_DDI_VIEWPORT viewports[16] = {};
   UINT scissorCount = 0;
   D3D10_DDI_RECT scissors[16] = {};
   uint32_t dirty = DIRTY_ALL;
   uint32_t renderWidth = 0, renderHeight = 0;
   uint32_t boundColorCount = 0;
   VkSampleCountFlagBits renderSamples = VK_SAMPLE_COUNT_1_BIT;
   bool renderCenteredSamples = false;
   VkDescriptorSet textureSet = VK_NULL_HANDLE, texelBufferSet = VK_NULL_HANDLE;
   std::vector<PendingClear> pendingClears;
   std::vector<Query *> activeQueries;
   Query *queriesWithSpares = nullptr;
   size_t querySparePools = 0; /* Query::spare entries across all queries */
   VkSampler defaultSampler = VK_NULL_HANDLE;
   uint64_t writeSerial = 1, barrierSerial = 0, bufferWriteSerial = 0;

   FrameStats stats;
   FrameCounters frame;
   uint64_t firstCommandQpc = 0;

   /* Sequence the command buffer being recorded will signal. */
   uint64_t recordingSeq() const { return submitted + 1; }
   uint64_t lastSeq() const { return cmdHasWork ? recordingSeq() : submitted; }
   uint64_t completed();
   void setError(HRESULT hr, const char *file, int line);
};

#define TG_ERROR(dev, hr) (dev)->setError((hr), __FILE__, __LINE__)

struct RemovalOnlyErrorScope {
   Device *dev;
   bool previous;
   explicit RemovalOnlyErrorScope(Device *dev)
      : dev(dev), previous(dev->removalOnlyErrors) { dev->removalOnlyErrors = true; }
   ~RemovalOnlyErrorScope() { dev->removalOnlyErrors = previous; }
   RemovalOnlyErrorScope(const RemovalOnlyErrorScope &) = delete;
   RemovalOnlyErrorScope &operator=(const RemovalOnlyErrorScope &) = delete;
};

static inline Device *D(D3D10DDI_HDEVICE h) { return static_cast<DeviceSlot *>(h.pDrvPrivate)->state; }
static inline Device *DD(DXGI_DDI_HDEVICE h) { return reinterpret_cast<DeviceSlot *>(h)->state; }

struct DeviceDdiScope {
   Device *dev;
   explicit DeviceDdiScope(Device *value) : dev(value) {
      if (dev) {
         EnterCriticalSection(&dev->ddiMutex.section);
         ++dev->ddiMutex.depth;
      }
   }
   ~DeviceDdiScope() {
      if (dev) {
         --dev->ddiMutex.depth;
         LeaveCriticalSection(&dev->ddiMutex.section);
      }
   }
   DeviceDdiScope(const DeviceDdiScope &) = delete;
   DeviceDdiScope &operator=(const DeviceDdiScope &) = delete;
};

struct AmortizedToken {
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB callback = nullptr;
   D3D10DDI_HRTCORELAYER coreLayer = {};
};

AmortizedToken amortized_prepare(Device *dev);
void amortized_finish(Device *dev, AmortizedToken token);

inline Device *ddi_scope_device(D3D10DDI_HDEVICE h)
{
   return h.pDrvPrivate ? D(h) : nullptr;
}

template<typename Args> inline auto ddi_scope_device(Args *args) -> decltype(DD(args->hDevice))
{
   return args && args->hDevice ? DD(args->hDevice) : nullptr;
}

template<typename Signature, Signature function> struct DeviceDdiEntry;
template<typename Result, typename First, typename... Rest,
         Result (APIENTRY *function)(First, Rest...)>
struct DeviceDdiEntry<Result (APIENTRY *)(First, Rest...), function> {
   template<Device *(*resolve)(First)> static Result APIENTRY call(First first, Rest... rest) {
      Device *dev = resolve(first);
      AmortizedToken token{};
      if constexpr (std::is_void_v<Result>) {
         {
            DeviceDdiScope scope(dev);
            function(first, rest...);
            token = amortized_prepare(dev);
         }
         if (token.callback)
            amortized_finish(dev, token);
      } else {
         Result result;
         {
            DeviceDdiScope scope(dev);
            result = function(first, rest...);
            token = amortized_prepare(dev);
         }
         if (token.callback)
            amortized_finish(dev, token);
         return result;
      }
   }
};

/* Leave CalcPrivate* free-threaded. Device destruction owns its lock inside
 * release_device so the scope ends before the mutex itself is destroyed. */
#define TGD3D_WRAPPED_FN(table, member, function, resolve) \
   DeviceDdiEntry<decltype((table)->member), static_cast<decltype((table)->member)>(function)>::template call<resolve>
#define TGD3D_DEVICE_ENTRY(table, member, function) \
   (table)->member = TGD3D_WRAPPED_FN(table, member, function, ddi_scope_device)

enum class CommonDdi { Runtime, InsideLegacy9 };
#define TGD3D_COMMON_ENTRY(table, member, function, mode) \
   (table)->member = (mode) == CommonDdi::InsideLegacy9 ? (function) : TGD3D_WRAPPED_FN(table, member, function, ddi_scope_device)
static inline Resource *R(D3D10DDI_HRESOURCE h) { return static_cast<Resource *>(h.pDrvPrivate); }
static inline bool runtime_private_allocations(const Device *dev)
{
   return dev->nvk && dev->interfaceVersion >= D3D11_1_DDI_INTERFACE_VERSION;
}

/* tgd3d_device.cpp */
void device_fill_table(D3D10DDI_DEVICEFUNCS *table);
/* Typed bridge under development; not advertised until all required modern
 * device and DXGI operations have been implemented and checked. */
void device_fill_table11(D3D11_1DDI_DEVICEFUNCS *table);
void device_fill_table13(D3DWDDM1_3DDI_DEVICEFUNCS *table);
void device_fill_table20(D3DWDDM2_0DDI_DEVICEFUNCS *table);
SIZE_T APIENTRY CalcPrivateDeviceSize(D3D10DDI_HADAPTER, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *);
HRESULT initialize_graphics_device(Device *dev, bool use_runtime_queue, bool allow_independent);
void release_device(DeviceSlot *slot);
void release_device(DeviceSlot *slot, void (*releaseChildren)(void *), void *owner);
HRESULT APIENTRY CreateDevice(D3D10DDI_HADAPTER, D3D10DDIARG_CREATEDEVICE *);
void mark_amortized_processing(Device *dev);
AmortizedToken amortized_prepare(Device *dev);
void amortized_finish(Device *dev, AmortizedToken token);

/* tgd3d_cmd.cpp: command recording, submission and the queue fence */
VkCommandBuffer cmd_begin(Device *dev, ImageStorage *write = nullptr);
bool prepare_image_writes(Device *dev, const ImageStorage *const *images, UINT count);
VkCommandBuffer cmd_draw(Device *dev);        /* mark subsequent recording without inserting another barrier */
void end_rendering(Device *dev);
HRESULT flush(Device *dev, bool waitForSpace);
HRESULT flush_present(Device *dev, uint64_t *submitEnd = nullptr);
void trace_frame(Device *dev, HRESULT result);
void command_barrier(Device *dev);
HRESULT wait_sequence(Device *dev, uint64_t seq, tgd3d_wait_reason reason);
bool cleanup_idle(Device *dev);
bool sequence_done(Device *dev, uint64_t seq);
void retire(Device *dev, bool force = false);
HRESULT sync_create(Device *dev);
void sync_destroy(Device *dev);
HRESULT cmd_create(Device *dev);
void cmd_destroy(Device *dev);
bool reserve_deferred(Device *dev, size_t count = 1);
void unreserve_deferred(Device *dev, size_t count = 1);
struct DeferredReserveScope {
   Device *dev = nullptr;
   size_t count = 0;
   bool reserved = false;
   DeferredReserveScope(Device *d, size_t n = 1)
      : dev(d), count(n), reserved(d && (!n || reserve_deferred(d, n))) {}
   ~DeferredReserveScope() {
      if (reserved && count)
         unreserve_deferred(dev, count);
   }
   DeferredReserveScope(const DeferredReserveScope &) = delete;
   DeferredReserveScope &operator=(const DeferredReserveScope &) = delete;
   bool ok() const { return reserved; }
   void commit() { reserved = false; }
};
void defer(Device *dev, DeferredType type, uint64_t handle, uint64_t seq,
           VkImage image = VK_NULL_HANDLE);
void image_use(Device *dev, ImageStorage &storage, bool write);
void buffer_written(Device *dev);
void barrier_for_read(Device *dev, uint64_t writeSerial);
void flush_pending_clears(Device *dev, const View *except_bound);
void APIENTRY ClearView11(D3D10DDI_HDEVICE, D3D11DDI_HANDLETYPE, void *,
                          const FLOAT[4], const D3D10_DDI_RECT *, UINT);
void clear_depth_stencil_rects(Device *, View *, UINT, FLOAT, UINT8, const D3D10_DDI_RECT *, UINT);

/* tgd3d_upload.cpp */
HRESULT slice_alloc(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *slice);
HRESULT resource_slice_alloc(Resource *res, Slice *slice);
void resource_slice_detach(Resource *res);
HRESULT slice_map(Device *dev, Slice slice);
void slice_unmap(Device *dev, Slice slice);
void slice_release(Device *dev, Slice slice, uint64_t lastUse);
void upload_destroy(Device *dev);
void upload_trim(Device *dev);

/* tgd3d_resource.cpp */
HRESULT resource_result(VkResult result);
void resource_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void create_resource_with_stride(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERESOURCE *,
                                 D3D10DDI_HRESOURCE, D3D10DDI_HRTRESOURCE, UINT stride);
void resource_creation_error(Device *dev, HRESULT hr, DXGI_DDI_PRIMARY_DESC *primary = nullptr);
VkImageView view_get(View *view, bool arrayed = false);
VkBufferView view_get_buffer(View *view);
void create_depth_stencil_view(Device *dev, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *args,
                               void *memory, UINT flags);
void resource_unbind(Device *dev, Resource *res);
RuntimeResource *resource_runtime(const Resource *res);
HRESULT image_create(Device *dev, Resource *res);
void storage_destroy(Device *dev, ImageStorage &storage, bool immediate);

/* tgd3d_state.cpp */
void state_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void set_constant_buffers(Device *dev, Stage stage, UINT start, UINT count,
                          const D3D10DDI_HRESOURCE *buffers,
                          const UINT *first = nullptr, const UINT *sizes = nullptr);
void set_shader_resources(Device *, Stage, UINT, UINT, const D3D10DDI_HSHADERRESOURCEVIEW *);
void set_samplers(Device *, Stage, UINT, UINT, const D3D10DDI_HSAMPLER *);
bool blend_uses_dual_source(const BlendState *state);

/* tgd3d_shader.cpp */
void shader_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
// Constructs at caller-owned storage on success; failure leaves no live Shader.
HRESULT create_legacy9_shader(Device *dev, const std::shared_ptr<const legacy9::ShaderSource> &source, Shader *storage);
VkShaderEXT shader_variant(Shader *shader, uint64_t key, const std::shared_ptr<const StreamOutput> &capture = {});
void create_shader11(D3D10DDI_HDEVICE, const UINT *, D3D10DDI_HSHADER, Stage,
                     const D3D11_1DDIARG_STAGE_IO_SIGNATURES *, const D3D11_1DDIARG_SIGNATURE_ENTRY2 *patch = nullptr,
                     UINT patchCount = 0, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *so = nullptr);
void set_graphics_shader(D3D10DDI_HDEVICE, D3D10DDI_HSHADER, Stage);
struct GraphicsShaderShortcut;
VkResult create_shader_cached(Device *dev, const VkShaderCreateInfoEXT &info, VkShaderEXT *shader,
                              const Shader *compute = nullptr, const GraphicsShaderShortcut *shortcut = nullptr,
                              ShaderProgramRequest *program = nullptr);
void release_shader_program(Device *dev, ShaderProgram *program, uint64_t sequence);
void retire_shader_programs(Device *dev, uint64_t completed);
void seal_shader_programs(Device *dev);
void destroy_shader_programs(Device *dev); /* only after the existing idle proof */

/* tgd3d_draw.cpp */
void draw_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void APIENTRY DrawIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset);
void APIENTRY DrawIndexedIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset);
HRESULT device_layouts_create(Device *dev);
void device_layouts_destroy(Device *dev);
VkDescriptorSet descriptor_set_alloc(Device *dev, uint32_t set);
VkDescriptorSet alloc_descriptor_snapshot(Device *dev, VkDescriptorSetLayout layout);
bool srv_matches(uint8_t kind, const View *view);
void APIENTRY CreateComputeShader(D3D10DDI_HDEVICE, const UINT *, D3D10DDI_HSHADER, D3D10DDI_HRTSHADER);
void APIENTRY CsSetShader(D3D10DDI_HDEVICE, D3D10DDI_HSHADER);
void APIENTRY CsSetShaderResources(D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSHADERRESOURCEVIEW *);
void APIENTRY CsSetSamplers(D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSAMPLER *);
void APIENTRY CsSetUavs(D3D10DDI_HDEVICE, UINT, UINT, const D3D11DDI_HUNORDEREDACCESSVIEW *, const UINT *);
bool set_uavs(Device *, View **slots, UINT start, UINT count, const D3D11DDI_HUNORDEREDACCESSVIEW *, const UINT *);
bool bind_graphics_uavs(Device *, VkCommandBuffer);
void APIENTRY Dispatch11(D3D10DDI_HDEVICE, UINT, UINT, UINT);
void APIENTRY DispatchIndirect11(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT);
void APIENTRY ClearUavUint11(D3D10DDI_HDEVICE, D3D11DDI_HUNORDEREDACCESSVIEW, const UINT[4]);
void APIENTRY CopyStructureCount11(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT, D3D11DDI_HUNORDEREDACCESSVIEW);
void APIENTRY CreateUav11(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *,
                          D3D11DDI_HUNORDEREDACCESSVIEW, D3D11DDI_HRTUNORDEREDACCESSVIEW);
void APIENTRY DestroyUav11(D3D10DDI_HDEVICE, D3D11DDI_HUNORDEREDACCESSVIEW);
void create_buffer_srv11(Device *, Resource *, void *memory, UINT first, UINT count, DXGI_FORMAT, UINT flags);

/* tgd3d_query.cpp */
void query_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void query_trim(Device *dev);
void query_pass_begin(Device *dev, VkCommandBuffer cmd, bool compute = false);
void query_pass_end(Device *dev, VkCommandBuffer cmd);
bool capture_indirect_invocations(Device *, VkCommandBuffer, Resource *arguments, UINT offset, UINT groupSize);

/* tgd3d_dxgi.cpp */
void dxgi_fill_table(DXGI1_1_DDI_BASE_FUNCTIONS *table, bool has_resolve);
/* Video integration is not advertised until its runtime/resources are ready. */
void video_fill_table(D3D11_1DDI_VIDEODEVICEFUNCS *table);
HRESULT video_clear_output_view(Device *dev, void *handle, const FLOAT color[4],
                               const D3D10_DDI_RECT *rects, UINT count);
void video_adapter_init(Adapter *adapter);
bool video_device_supported(const Device *dev);
bool video_device_destroy(Device *dev);
/* Versioned presentation tables, paired with the matching device ABI. */
void dxgi_fill_presentation13(DXGI1_3_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_presentation12(DXGI1_2_DDI_BASE_FUNCTIONS *table, bool has_mpo);
void dxgi_fill_presentation14(DXGI1_4_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_residency13(DXGI1_3_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_residency12(DXGI1_2_DDI_BASE_FUNCTIONS *table);
HRESULT APIENTRY TrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *args);
HRESULT trim_memory(Device *dev);
uint64_t resource_last_use(const Resource *res);
struct ResidencyScan {
   uint64_t scanned = 0;
   uint64_t used = 0;
   uint64_t makeResidentTicks = 0;
};
HRESULT prepare_resource_residency(Device *dev, ResidencyScan *scan = nullptr);
bool direct_flip_compatible(Device *dev, const Resource *source, const Resource *target);
HRESULT rotated_blit(Device *dev, const DXGI_DDI_ARG_BLT *args, const RECT *source = nullptr);
HRESULT blit_bgra_targets(Device *dev, Resource *dst, UINT dstSub, const RECT &target,
                          Resource *src, UINT srcSub, const RECT &source);
void blit_destroy(Device *dev);
#ifdef TGD3D_RED_PRIMARY_CONTROL
HRESULT red_primary_clear(Device *dev, Resource *res, UINT subresource);
#endif

/* tgd3d_runtime.cpp: runtime-owned WDDM allocations */
using RuntimeSharedDescription = tg_gpu_shared_description;
HRESULT runtime_shared_tiled_validate(Device *dev, const Resource *res);
HRESULT runtime_shared_tiled_create(Device *dev, const Resource *res,
   const VkImageCreateInfo &image, const VkMemoryRequirements &requirements, RuntimeResource **out);
HRESULT runtime_shared_tiled_check(Device *dev, const RuntimeResource *owner,
   const VkImageCreateInfo &image, const VkMemoryRequirements &requirements);
bool runtime_is_tiled_shared(const RuntimeResource *owner);
UINT runtime_shared_layers(const RuntimeResource *owner);
HRESULT runtime_device_create(Device *dev);
void runtime_copy_callbacks(D3DDDI_DEVICECALLBACKS *out, const D3DDDI_DEVICECALLBACKS *in);
void runtime_device_destroy(Device *dev);
HRESULT runtime_private_create(Device *dev, D3D10DDI_HRTRESOURCE resource,
                                uint64_t bytes, RuntimeResource **out);
bool runtime_requires_resource_lifetime(const RuntimeResource *resource);
bool runtime_is_offered(const RuntimeResource *resource);
HRESULT runtime_make_resident(Device *dev, RuntimeResource *resource);
HRESULT runtime_evict(RuntimeResource *resource, uint64_t *bytes, uint64_t *remaining_budget = nullptr);
HRESULT trim_residency_for_allocation(Device *dev, RuntimeResource *exclude,
                                     uint64_t requested, uint64_t *released);
HRESULT runtime_offer(Device *dev, RuntimeResource *const *resources, UINT count,
                       D3DDDI_OFFER_PRIORITY priority);
HRESULT runtime_reclaim(Device *dev, RuntimeResource *const *resources, UINT count, BOOL *discarded);
HRESULT runtime_primary_create(Device *dev, const D3D10DDIARG_CREATERESOURCE *desc,
                               D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out,
                               UINT *width, UINT *height, UINT *pitch);
bool runtime_linear_back_buffer(const Device *dev, const D3D10DDIARG_CREATERESOURCE *desc);
HRESULT runtime_shared_create(Device *dev, const D3D10DDIARG_CREATERESOURCE *desc,
                              D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out, UINT *pitch);
HRESULT runtime_shared_open(Device *dev, const D3D10DDIARG_OPENRESOURCE *args,
                            D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out,
                            RuntimeSharedDescription *description);
/* Releases GPU mappings, then the runtime allocation. The caller has already
 * destroyed every Vulkan object that referenced the backing. */
HRESULT runtime_destroy(RuntimeResource *resource);
void park_image(Device *dev, ImageStorage &storage);
void release_parked_images(Device *dev);
void seal_runtime_owners(Device *dev);
HRESULT runtime_queue_prepare(Device *dev, wsi_win32_runtime *transport);
HRESULT runtime_queue_quiesce(Device *dev);
HRESULT runtime_queue_finish(Device *dev);
HRESULT runtime_set_display_mode(RuntimeResource *resource, Device *dev, UINT subresource);
bool runtime_is_primary(const RuntimeResource *resource);
/* Immutable allocation geometry distinguishes DP identity from the panel's
 * 1280x720 column scan. No board-name inference in the common user-mode DLL. */
bool runtime_primary_external(const RuntimeResource *resource);
bool runtime_is_displayable(const RuntimeResource *resource);
bool runtime_primary_compatible(const RuntimeResource *source, const RuntimeResource *target);
D3DKMT_HANDLE runtime_allocation(const RuntimeResource *resource);
void runtime_rebind(RuntimeResource *resource, D3D10DDI_HRTRESOURCE runtime);
/* Binds `image` to the runtime allocation: NVK owner import, or a host
 * pointer in the test build. No pixels are copied on either path. */
HRESULT runtime_bind_image(Device *dev, RuntimeResource *resource, VkImage image,
                           VkDeviceMemory *memory, uint32_t *written_allocation = nullptr);
HRESULT runtime_bind_buffer(Device *dev, RuntimeResource *resource, VkBuffer buffer,
                            VkDeviceMemory *memory);

}

#endif
