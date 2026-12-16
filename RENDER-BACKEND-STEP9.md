# RENDER-BACKEND-STEP9 — 常驻上下文与 pipeline 缓存（r17）

r16 的 GPU 后端每画一次就新建 instance / device / render pass / shader module /
pipeline / 各种 buffer，然后全部销毁。那条路径**正确但不可用**：一帧几十个
draw 就是几十次设备创建。这一轮把它变成真正的运行时形态——**进程内一份常驻
上下文，按内容键缓存 pipeline 与渲染目标**，每次 draw 只剩"重置一个命令缓冲、
提交、等一个 fence"。

默认运行时行为仍然不变：`mz_vk.c` 不在 `MAIN_SOURCES` 里，CPU raster 依旧是
默认路径，默认构建不需要 Vulkan 头文件。

## 新增 / 修改

| 文件 | 说明 |
|---|---|
| `src/mz_vk.h` | 增加生命周期 API（`mz_vk_init` / `mz_vk_shutdown` / `mz_vk_ready`）、统计（`mz_vk_stats_t`）、`mz_vk_pipe_t` 混合状态；`mz_vk_draw_t` 尾部追加 `pipe` |
| `src/mz_vk.c` | 重写为常驻上下文 + 三张缓存表 + 常驻映射缓冲区；viewport/scissor 改为动态状态 |
| `test_vk_offscreen.c` | 从 7 项像素断言扩到 **30 项**：像素 + 缓存命中/未命中 + 尺寸无关性 + 关闭重建 |
| `tools/patch_vk_ctx.py` | 幂等补丁 r16 → r17（自包含上述三个文件） |

## 生命周期的形状

```c
int  mz_vk_init(char *err, size_t errlen);  /* 幂等；draw 会隐式调用 */
void mz_vk_shutdown(void);                  /* 可重复调用；之后 draw 会重建 */
int  mz_vk_ready(void);
void mz_vk_get_stats(mz_vk_stats_t *out);
```

`ctx_init` 只做一次的事：instance → 物理设备（首个带 graphics queue，可用
`MZ_VK_DEVICE=idx` 指定）→ device/queue → command pool（带
`RESET_COMMAND_BUFFER_BIT`）+ 一个命令缓冲 + fence → render pass →
descriptor set layout（5 binding）→ pipeline layout → sampler → **一个**
descriptor pool + **一份** descriptor set → 常驻映射的 uniform buffer。

`ctx_destroy` 顺序相反，并且先 `vkDeviceWaitIdle`。统计计数器放在上下文之外的
静态变量里，所以 `mz_vk_shutdown()` 之后 `ctx_inits` 这类"生命周期计数"不会丢。

## 三张缓存表

| 表 | key | 容量/淘汰 | 命中效果 |
|---|---|---|---|
| shader module | FNV-1a(SPIR-V 字节) + 长度 | 64，轮转覆盖 | 不重复 `vkCreateShaderModule` |
| graphics pipeline | (VS hash, PS hash, 顶点布局签名, stride, 混合状态) | 64，LRU | 不重复 `vkCreateGraphicsPipelines` |
| render target | (width, height) | 4，LRU（image+view+framebuffer 一起淘汰） | 不重复建附件 |

顶点布局签名 `layout_sig()` 逐属性混入 `reg / type / offset / stream` 以及
stride 和 `transformed`，所以"同一对 shader、不同 FVF"不会撞键。

shader module 的淘汰是安全的：`VkShaderModule` 只在创建 pipeline 时需要，已经
建好的 pipeline 不引用它。

## pipeline 与尺寸解耦

r16 把 viewport 烘进 pipeline，于是"64×64 的 pipeline"不能用于 32×24。r17 把
`VK_DYNAMIC_STATE_VIEWPORT` / `VK_DYNAMIC_STATE_SCISSOR` 打开（Vulkan 1.0 核心
状态，非扩展），pipeline 里 `pViewports`/`pScissors` 留空，每次 draw 用
`vkCmdSetViewport` / `vkCmdSetScissor` 给值。

结果是 pipeline key 里**没有尺寸**，同一份 shader 在窗口大小变化时不会重新编译。
测试第 4 pass 专门验证这点：换到 32×24 只增加 `targets_created`，
`pipelines_created` 不变。

Y 翻转也随之下沉为每帧决策：有 `VK_KHR_maintenance1` 就用负高度 viewport，否则
用正高度 + 读回翻行。新增 `MZ_VK_NO_M1=1` 强制走正高度路径，让回退分支在支持负
高度的设备上也能被测到。

## 常驻缓冲区

`ubo`（固定 1536 B）、`vbo`、纹理 staging、读回缓冲都是
`HOST_VISIBLE | HOST_COHERENT` 且在**创建后一直保持映射**（r16 是每次 map/unmap）。
`dynbuf_ensure()` 只在容量不足时重建，并按 1.25 倍留头寸，避免尺寸抖动导致反复
分配。四块常量仍按 0 / 256 / 1024 / 1280 摆放，descriptor set 每次 draw 重写
（5 个 write，fence 之后才写，没有 in-flight 冲突）。

纹理只缓存 image/view **按尺寸**，内容每次都重传：调用方给的是 CPU 像素指针，
无法证明内容未变，所以不做内容级去重（见"边界"）。

## 混合状态进入 pipeline 键

`mz_vk_pipe_t { blend_enable, src_blend, dst_blend }`，全零 = 不混合 = r16 行为，
所以旧调用方传 `NULL` 时像素完全不变。混合因子直接用 `VkBlendFactor` 数值，
由 shim 负责从 `D3DRS_SRCBLEND/DESTBLEND` 映射。它进 cache key，因此
"同一对 shader 的透明/不透明两个变体"会得到两条 pipeline 而不是互相覆盖——
测试第 3 pass 验证：混合开启后 `pipelines_created` +1、`shaders_created` 不变
（命中缓存）、`shader_hits` +2。

## 测试（30 项断言）

同一份链：`mz_sg_fixed_programs` → `mz_sm2_decode` → `mz_sm2_glsl` →
`glslang -V --target-env vulkan1.0` → `mz_vk_offscreen`。

| pass | 内容 | 关键断言 |
|---|---|---|
| 0 | 显式 `mz_vk_init` | `ctx_inits == 1` |
| 1 | 64×64 全屏四色四边形，不透明 | 四角颜色 / alpha；`draws==1`、`pipelines_created==1`、`shaders_created==2`、`targets_created==1` |
| 2 | 左半 quad + 换 clear | 右半是 clear 色；`ctx_inits==1`、`pipelines_created==1`、`pipeline_hits>0`、`target_hits>0` |
| 3 | 1×1 半透明白 + `SRC_ALPHA/ONE_MINUS_SRC_ALPHA` 叠在黑上 | 像素 ≈128 且 RGB 中性；`pipelines_created` +1、`shaders_created` 仍 2、`shader_hits>=2` |
| 4 | 换 32×24 目标，同 pipeline | `targets_created` +1、`pipelines_created` 不变、小目标像素仍 ≈128 |
| 5 | `mz_vk_shutdown()` 后再画 | `mz_vk_ready()==0`；重建后 `ctx_inits==2`、`pipelines_created==3`、`shaders_created==4`；像素仍正确 |

实测 30 项全过（`fails=0`）。

## 两个后端 × 两条 Y 路径

| 后端 | 平台 | 设备 | 负高度 | 正高度(翻行) |
|---|---|---|---|---|
| 硬件 | Windows 原生 | `AMD Radeon(TM) Graphics`（Renoir, Vulkan 1.3.217） | 30/30 | 30/30 |
| 软件 | WSL1 `UbuntuRecomp` | `llvmpipe (LLVM 22.1.2, 256 bits)`（lavapipe, Vulkan 1.4.354） | 30/30 | 30/30 |

四组跑出来的 PNG（`mz_vk_test.png` / `_clear` / `_blend` / `_small`）逐像素一致；
混合图为均匀 `RGB(128,128,128)`，与 `0.5*white over black` 相符。

## 构建与运行

**Linux（含 WSL1 lavapipe）**

```sh
cc -std=c11 -O2 -Isrc test_vk_offscreen.c src/mz_vk.c src/mz_sm2dec.c \
   src/mz_sm2glsl.c src/mz_shadergen.c -ldl -o test_vk_offscreen
./test_vk_offscreen                       # 需要 glslangValidator，或设 MZ_GLSLANG
MZ_VK_NO_M1=1 ./test_vk_offscreen         # 强制正高度 + 翻行分支
```

**Windows（mingw-w64，不需要 import lib）**

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Isrc -I/path/to/Vulkan-Headers/include \
  test_vk_offscreen.c src/mz_vk.c src/mz_sm2dec.c src/mz_sm2glsl.c src/mz_shadergen.c \
  -o test_vk_offscreen.exe
set MZ_GLSLANG=C:/path/to/glslang.exe
test_vk_offscreen.exe
```

环境变量：`MZ_VK_DEVICE`（物理设备序号）、`MZ_VK_NO_M1`（禁用负高度）、
`MZ_GLSLANG`（glslang 路径）。

## 验证记录

- 30/30 断言 × 2 后端 × 2 Y 路径，全部 `fails=0`。
- `mz_vk.c` 在 Linux 上 `-Wall -Wextra -Werror` 干净；Windows mingw 亦无警告。
- `verify_gen` 433/433；`check_includes` 0。
- 回归：`test_shadergen.c`、`test_sm2glsl.c` 仍全过（本轮未触碰这两个模块）。
- `patch_vk_ctx.py` 幂等；fresh r16 + 脚本与工作树三个文件逐字节一致。
- 行尾：三个文件均 LF。

## 诚实边界（本轮未做）

- **未接 shim**：`mz_vk.c` 仍不在 `MAIN_SOURCES`，`montezuma_d3d8.c` 未调用它，
  CPU raster 是默认路径；`MONTEZUMA_RENDER_BACKEND=vk` 开关还没有。
- **未窗口化**：没有 `VkSurfaceKHR` / swapchain / present，仍是离屏 + 读回。
  A 帧的读回成本（约 W*H*4 字节 PCIe 往返）在这个形态下不可省。
- **单线程**：一个 device、一个 queue、一个命令缓冲、一份 descriptor set，
  只在渲染线程调用；不满足这条前提会破坏 fence 的串行假设。
- **纹理内容不去重**：只按尺寸复用 image；每次 draw 全量重传。真要做需要调用方
  给出内容标识（如纹理句柄 + 版本号）。
- **状态仍不完整**：无深度/模板/裁剪/scissor 状态（scissor 恒等于整屏）、
  采样器固定 NEAREST/clamp（不读 tss）、纹理固定 RGBA8（不读 D3D 格式/调色板）、
  拓扑固定三角形列表、混合只支持 color/alpha 同因子。
- **顶点路径**：只有 FVF 0x144 一路进过像素断言；其它 FVF 只经过 `layout_sig`
  与 `decl_format` 的类型映射，没有 golden 图。
- **glslang 仍是外部工具**：运行时产出 SPIR-V 仍需内嵌 glslang 或预生成缓存，
  这是接入阶段的问题；缓存表只是让"已编译过的程序"不再重复创建 Vulkan 对象。

## 下一步（建议顺序）

1. 在 `montezuma_d3d8.c` 的 `draw_tri` / `publish_frame` 挂钩，
   `MONTEZUMA_RENDER_BACKEND=vk` 开关，与 CPU raster 同帧对照（CPU 结果做基准）；
2. 窗口化 + swapchain + present（SDL2/X11/wl），把离屏读回换成直接呈现；
3. 按 tss/RS 填 VSP/PSP、采样器过滤与寻址、混合因子映射（`D3DBLEND`→`VkBlendFactor`）；
4. 纹理格式：D3D 的 A8R8G8B8 / 调色板 / 16 位 → `VkFormat` + 转换上传。
