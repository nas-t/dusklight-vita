#pragma once
// The few WebGPU types that Aurora's GX headers name. On the Vita a texture is an OpenGL texture of
// vitaGL2 (see platforms/vita/src/gfx_vita.cpp); everything else only has to exist for the compiler.
#include <cstdint>
#include <memory>
#include <string_view>

struct WGPUBindGroupDescriptor;

namespace wgpu {
struct GlTexture {
  uint32_t id = 0;
  uint32_t framebuffer = 0;
  uint32_t reuse = 0;  // Width and height, if another texture may take the place of this one
  ~GlTexture();
};
struct TextureView {
  std::shared_ptr<GlTexture> gl;
  explicit operator bool() const { return gl != nullptr; }
};
struct Texture {
  std::shared_ptr<GlTexture> gl;
  explicit operator bool() const { return gl != nullptr; }
};
struct Handle {
  explicit operator bool() const { return false; }
};
struct Buffer : Handle {};
struct Device : Handle {};
struct Queue : Handle {};
struct Surface : Handle {};
struct Instance : Handle {};
struct Sampler : Handle {};
struct BindGroup : Handle {};
struct BindGroupLayout : Handle {};
struct RenderPipeline : Handle {};
struct ShaderModule : Handle {};
struct CommandEncoder : Handle {};
struct RenderPassEncoder : Handle {};
struct AdapterInfo {};
struct Limits {};
struct SurfaceCapabilities {};
struct SamplerDescriptor {};
struct VertexBufferLayout {};
struct PassTimestampWrites {};
struct Extent3D {
  uint32_t width = 1, height = 1, depthOrArrayLayers = 1;
};
struct Color {
  double r = 0, g = 0, b = 0, a = 0;
};
struct StringView {
  std::string_view s;
  operator std::string_view() const { return s; }
};
enum class TextureFormat : uint32_t {
  Undefined, R8Unorm, RG8Unorm, RGBA8Unorm, BGRA8Unorm, BC1RGBAUnorm, R16Sint, R32Float, RGB10A2Unorm, Depth32Float,
  // Those of DDS files. Only BC3 works on the Vita.
  BC3RGBAUnorm, BC5RGUnorm, BC7RGBAUnorm, ASTC4x4Unorm, ASTC4x4UnormSrgb, ASTC5x4Unorm, ASTC5x4UnormSrgb, ASTC5x5Unorm, ASTC5x5UnormSrgb,
  ASTC6x5Unorm, ASTC6x5UnormSrgb, ASTC6x6Unorm, ASTC6x6UnormSrgb, ASTC8x5Unorm, ASTC8x5UnormSrgb, ASTC8x6Unorm, ASTC8x6UnormSrgb, ASTC8x8Unorm,
  ASTC8x8UnormSrgb, ASTC10x5Unorm, ASTC10x5UnormSrgb, ASTC10x6Unorm, ASTC10x6UnormSrgb, ASTC10x8Unorm, ASTC10x8UnormSrgb, ASTC10x10Unorm,
  ASTC10x10UnormSrgb, ASTC12x10Unorm, ASTC12x10UnormSrgb, ASTC12x12Unorm, ASTC12x12UnormSrgb,
};
enum class LoadOp : uint32_t { Undefined, Load, Clear };
enum class StoreOp : uint32_t { Undefined, Store, Discard };
enum class BackendType : uint32_t { Undefined, Null, OpenGLES };
enum class PresentMode : uint32_t { Undefined, Fifo };
struct SurfaceConfiguration {
  uint32_t width = 0, height = 0;
};
struct TexelCopyBufferLayout {
  uint64_t offset = 0;
  uint32_t bytesPerRow = 0, rowsPerImage = 0;
};
struct TexelCopyTextureInfo {
  Texture texture;
  uint32_t mipLevel = 0;
};
} // namespace wgpu
