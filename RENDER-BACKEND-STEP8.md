# RENDER-BACKEND-STEP8 — Vulkan 1.0 离屏绘制后端（r16）

本轮把 GPU 路径从"shader 能编译"推进到"在真实 Vulkan 设备上画出一帧像素并读回"。
新增的是 GPU 路径的最小完整单元：**一次 draw → 离屏 RGBA8 图像 → 读回**。
默认运行时行为完全不变（`mz_vk.c` 不进主二进制，见文末"边界"）。

## 新增 / 修改

| 文件 | 说明 |
|---|---|
| `src/mz_vk.h` / `src/mz_vk.c` | Vulkan 1.0 离屏绘制后端：`mz_vk_offscreen(const mz_vk_draw_t*, rgba_out, err, errlen)` |
| `test_vk_offscreen.c` | 端到端测试：状态 → SM2 → 解码 → GLSL → glslang → SPIR-V → 绘制 → 像素校验 + PNG |
| `src/mz_shadergen.h` | 去重 `MZ_OP_*` / `MZ_R_*` 枚举：改为 `#include "mz_sm2dec.h"`（单一来源），否则 r14 与 r15 的头文件不能进同一编译单元 |
| `tools/patch_vk.py` | 幂等补丁 r15 → r16（自包含上述 4 个文件的内容） |

## Vulkan 1.0 基线（延续上一轮锁定的策略）

- `apiVersion = VK_API_VERSION_1_0`，实例**不需要任何扩展**（离屏路径无 surface）。
- 传统 `VkRenderPass` + `VkFramebuffer`，不用 dynamic rendering / sync2 / descriptor indexing。
- 设备扩展仅**可选**启用 `VK_KHR_maintenance1`（见下），无其他要求。
- Loader **动态解析**（`LoadLibrary("vulkan-1.dll")` / `dlopen("libvulkan.so.1")` + `vkGetInstanceProcAddr`），
  编译期只需 Vulkan-Headers，**不需要链接 libvulkan / import lib**；测试可跑在真 GPU 或 Mesa lavapipe 上。

## 关键实现点

**1. 资源与流程（一次调用 = 一个完整离屏帧）**

instance → 物理设备（首个带 graphics queue 者，可用 `MZ_VK_DEVICE=idx` 指定）→ device/queue →
command pool/fence → 离屏 image（R8G8B8A8_UNORM，`COLOR_ATTACHMENT | TRANSFER_SRC`）→
render pass（CLEAR → STORE，finalLayout `TRANSFER_SRC_OPTIMAL`，带 external 依赖）→
framebuffer → shader module（VS/PS SPIR-V）→ descriptor set layout（5 binding）→ pipeline layout →
graphics pipeline → uniform buffer / vertex buffer / 纹理 staging + image + view + sampler → readback buffer →
descriptor set → 录制（纹理上传 barrier → render pass → 绘制 → barrier → copy image→buffer）→
submit / wait fence → 读回。

**2. Descriptor set 0（与 `mz_sm2glsl` 生成的 GLSL、recomp-kit 的 `d3d9_glsl.h` 完全对齐）**

| binding | 类型 | 内容 | 大小 |
|---|---|---|---|
| 0 | UNIFORM_BUFFER (VS) | VSC `vec4 c[8]` | 128 B |
| 1 | UNIFORM_BUFFER (VS) | VSP `halfpix, ascale[16], bgra` | 288 B |
| 2 | UNIFORM_BUFFER (FS) | PSC `vec4 c[2]` | 32 B |
| 3 | UNIFORM_BUFFER (FS) | PSP `alpha_ref, alpha_func, fog_mode, pad0, fog_color, fog_start/end/density/pad1` | 48 B |
| 4 | COMBINED_IMAGE_SAMPLER (FS) | `tx0` | — |

四块常量放在同一个 host-visible 缓冲，偏移 0 / 256 / 1024 / 1280（256 对齐）。

**3. 顶点输入：从 FVF 布局直接推导**

`mz_sg_layout_t.attr[]` 的 `offset / type / reg` 直接映射为 `VkVertexInputAttributeDescription`：
`location = reg`，`offset = attr.offset`，格式按 D3DDECLTYPE：
FLOAT1..4 → `R32(_G32)(_B32)(_A32)_SFLOAT`，D3DCOLOR → `R8G8B8A8_UNORM`（内存字节序即 R,G,B,A）。
FVF `0x144`（XYZRHW|DIFFUSE|TEX1）= stride 28：pos FLOAT4 @0(loc 0)、color D3DCOLOR @16(loc 5)、
texcoord FLOAT2 @20(loc 7)。缺省分量由 Vulkan 补 (0,0,0,1)，与 D3D9 一致。
`VK_FORMAT_UNDEFINED`（未支持的 decl type）会直接报错而不是静默画错。

**4. Y 方向与半像素：照搬 kit 的 Vulkan 约定**

- 生成的 VS 保持 D3D 的 clip space（y 向上），在 Vulkan 里若不处理会上下颠倒。
  kit 的 Vulkan host 用**负 viewport 高度**（`y = H, height = -H`）在屏空间翻转；
  本模块同样：有 `VK_KHR_maintenance1` 就启用并使用负高度；没有则用正高度 + **读回时翻行**，
  输出永远是 D3D 的 top-down（row 0 = 上）。
- `VSP.halfpix = ((63/64)/W, -(63/64)/H)`，与 kit 完全相同（D3D9 像素角采样 vs Vulkan 像素中心，
  63/64 是 Wine 用过的经验系数）；测试里 `negative-viewport=1` 已实际走到。

**5. 测试（`test_vk_offscreen.c`）**

固定状态：FVF 0x144、viewport 64×64、stage0 用 2D 纹理（2×2 四色：红/绿/蓝/白）、
常量由 `mz_sg_fixed_programs` 生成（c[4]=(2/W,-2/H,1,0)、c[5]=(-1,1,0,0)）。

链路：`mz_sg_fixed_programs` (SM2 272/232 B) → `mz_sm2_decode` → `mz_sm2_glsl` (2558/2648 B) →
`glslang -V --target-env vulkan1.0` → SPIR-V 7100/7324 B → `mz_vk_offscreen` → 像素断言 + PNG。

断言：

```
ok:   top-left = red (texel 0,0)
ok:   top-right = green (texel 1,0)
ok:   bottom-left = blue (texel 0,1)
ok:   bottom-right = white (texel 1,1)
ok:   alpha = 255
ok:   right half = clear colour 0x112233      # 第二次 draw 只覆盖左半，右半须为 clear
ok:   left half still red
fails=0
```

**6. 两个后端实测结果**

| 后端 | 平台 | 设备 | 结果 |
|---|---|---|---|
| 硬件 | Windows 原生 | `AMD Radeon(TM) Graphics`（Renoir，Vulkan 1.3.217，负 viewport） | 7/7 通过 |
| 软件 | WSL1 `UbuntuRecomp` | `llvmpipe (LLVM 22.1.2, 256 bits)`（Vulkan 1.4.354，lavapipe，负 viewport） | 7/7 通过 |

两边输出 PNG 一致；肉眼确认：红/绿/蓝/白四个 32×32 象限，上红下蓝（Y 正确）。

## 构建与运行

**Linux（含 WSL1 lavapipe）**

```sh
cc -std=c11 -O2 -Isrc test_vk_offscreen.c src/mz_vk.c src/mz_sm2dec.c \
   src/mz_sm2glsl.c src/mz_shadergen.c -ldl -o test_vk_offscreen
./test_vk_offscreen                     # 需要 PATH 里有 glslangValidator（或设 MZ_GLSLANG）
```

**Windows（mingw-w64，不需要 import lib）**

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Isrc -I/path/to/Vulkan-Headers/include \
  test_vk_offscreen.c src/mz_vk.c src/mz_sm2dec.c src/mz_sm2glsl.c src/mz_shadergen.c \
  -o test_vk_offscreen.exe
set MZ_GLSLANG=C:/path/to/glslang.exe
test_vk_offscreen.exe
```

环境变量：`MZ_VK_DEVICE`（物理设备序号，默认首个带 graphics queue 的）、`MZ_GLSLANG`（glslang 路径）。
输出：`mz_vk_test.png`、`mz_vk_test_clear.png`（64×64，未压缩 stored-zlib PNG，自包含不依赖 libz）。

## 验证记录

- WSL1(lavapipe) 与 Windows(AMD) 均：7 项像素断言全过，负 viewport 生效。
- `verify_gen` 433/433、`check_includes` 0。
- 既有测试回归：`test_shadergen.c`、`test_sm2glsl.c` 在枚举去重后仍 `-Wall -Wextra -Werror` 全过。
- `patch_vk.py` 幂等；fresh r15 + 脚本与工作树 4 个文件逐字节一致。
- 行尾：新增/修改文件均为 LF。

## 诚实边界（本轮未做）

- **每次调用都新建 instance/device/pipeline**——正确但慢，是验证用的简洁实现，不是运行时性能形态；
  接 shim 前需要改成常驻上下文 + 按 SM2 FNV 缓存 pipeline/descriptor。
- **未接 shim**：`mz_vk.c` 没有加进 `CMakeLists.txt` 的 `MAIN_SOURCES`，默认构建不编译它
  （缺少 Vulkan 头文件的机器不受影响）；`montezuma_d3d8.c` 未调用，CPU raster 仍是默认路径。
- **未实现窗口化 / swapchain / present**：只有离屏 PNG；`VkSurfaceKHR`、`VK_KHR_swapchain` 留待下一步。
- **状态固定**：混合/深度/裁剪/alpha-test 状态未驱动（shader 内 alpha_test/fog 按 PSP 值工作，
  但 pipeline 固定无混合、无深度、无 scissor）；采样器固定 NEAREST/clamp（不读 tss 状态）；
  纹理固定 RGBA8（不读 D3D 格式/调色板）；顶点只有 FVF 0x144 这一路验证过。
- **glslang 仍是外部工具**：`mz_vk` 只吃 SPIR-V 字节；测试用命令行 glslang 编译 GLSL，
  运行时如何产出 SPIR-V（内嵌 glslang 或预生成缓存）是接入阶段的问题。
- 非 transformed（XYZ+矩阵）路径、多纹理/多阶段混合未进 golden。

## 下一步（建议顺序）

1. 常驻上下文（instance/device 只建一次；pipeline/descriptor 按 `mz_sg_code_key` 缓存）；
2. 在 `montezuma_d3d8.c` 的 `draw_tri` / `publish_frame` 处挂钩，`MONTEZUMA_RENDER_BACKEND=vk`
   开关，与 CPU raster 同帧对照（先用 CPU 结果做基准）；
3. 窗口化 + swapchain + present（SDL2/X11）；
4. 按 tss/RS 填 VSP/PSP、采样器与混合状态。
