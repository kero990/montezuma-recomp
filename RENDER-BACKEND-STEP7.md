# Render Backend — Step 7: SM2 → Vulkan GLSL 翻译器 (r15)

## 本轮目标与结论

完成路线 A 渲染链里最后一块**能在本机确定性完成**的拼图：把 recomp-kit 的
SM2（D3D9 Shader Model 2）字节码 → Vulkan GLSL 翻译器，clean-room 移植为独立
C11 模块。至此 host 侧 shader 链完整闭合成一条可验证的流水线：

```
mz_draw_state_t ──mz_shadergen(r14)──> SM2 字节码
      ──mz_sm2dec(r15)──> 结构化指令 ──mz_sm2glsl(r15)──> Vulkan GLSL 4.50
      ──glslang --target-env vulkan1.0──> SPIR-V 1.0
```

**验证结果：这条链的三段输出，与 kit 原始 C++ 实现逐字节一致**（SM2 解码指令、
GLSL 源文本、SPIR-V 二进制）。

## Vulkan 版本基线：1.0（用户决策：老游戏、低适配平台）

- `VkApplicationInfo.apiVersion = VK_API_VERSION_1_0`
- 用传统 `VkRenderPass + VkFramebuffer`，**不用** 1.2 的 dynamic rendering
- 设备扩展只要 `VK_KHR_swapchain`；实例扩展只要 `VK_KHR_surface` + 平台 surface
- **不用** synchronization2 / timeline semaphore / descriptor indexing / mesh shader
- glslang 用 `--target-env vulkan1.0`，产出 SPIR-V 1.0（已验证）
- 这样 Android（Vulkan 1.0 老设备）、MoltenVK（iOS/macOS）、ARM64 Linux 全覆盖

生成的 GLSL 沿用 kit 的 descriptor set 0 布局（与版本无关）：
- binding 0 `VSC` 顶点常量、binding 1 `VSP` 顶点参数
- binding 2 `PSC` 像素常量、binding 3 `PSP` 像素参数
- binding 4+i 每 stage 的 combined image sampler

## 工具链（本机安装，非侵入、不进源码库）

| 组件 | 来源 | 版本 | 用途 |
|---|---|---|---|
| Vulkan-Headers | KhronosGroup/Vulkan-Headers | main | Vulkan API 头文件（编译 mz_vk.c 时） |
| glslang | KhronosGroup/glslang main-tot | 16.7.0 | `glslang.exe` 编译 GLSL→SPIR-V；带 C API 头 + 静态库 |

- 均经国内代理 `ghfast.top` 下载（直连 GitHub 卡在 22MB、codeload 不支持 Range 续传）。
- 落盘在 `work/_research/vk-toolchain/`，仅研究/验证用，**不进入源码包**。
- 新 glslang 可执行文件名为 `glslang.exe`（统一 CLI，取代旧 `glslangValidator.exe`）。

## 新增文件

- `src/mz_sm2dec.h/.c` — SM2 字节码解码器：`operand_count`/`instruction_words`/
  `load` 的 C11 移植。输出结构化指令（opcode/dst/src[4]/swizzle/mod/dcl/def/sampler）。
  只用 `<stdint.h>/<stddef.h>/<string.h>`，无 guest 指针/x86.h/runtime。
- `src/mz_sm2glsl.h/.c` — GLSL 生成器：`Gen` 类的 C11 移植，GLSL 路径。
  `emit_src`/`emit_write`/`emit_sample` + 全 opcode 分派 + vs/ps source 组装，
  输出与 kit `d3d9_glsl.h` 逐字节一致。
- `test_sm2glsl.c` — 自包含 golden 测试：内嵌 r14 产出的 SM2 字节（272B VS /
  232B PS），解码+生成后校验 GLSL 长度 + FNV 摘要 + 关键行；无需外部文件。
- `tools/patch_sm2glsl.py` — r14→r15 幂等补丁脚本（自包含全部新文件内容）。
- `CMakeLists.txt` — MAIN_SOURCES 加入两个新 .c。默认构建行为不变。

## 验证证据

1. **解码逐指令一致**：C 解码器对 golden SM2 输出的 28 条指令（VS 14 + PS 14），
   与 kit 解码器 dump 逐行 diff 完全相同（寄存器类型/索引/掩码/swizzle/mod/rel）。
2. **GLSL 逐字节一致**：C 生成器输出 VS 2558B / PS 2648B，
   与 kit `d3d9_glsl.h` 生成的 `.vert/.frag` `memcmp` 完全相同。
3. **SPIR-V 逐字节一致**：两边 GLSL 经 glslang `--target-env vulkan1.0` 编译，
   VS 7100B / PS 7324B 二进制 `cmp` 完全相同。
4. 编写期靠 golden 抓到 3 个真实移植 bug：PS 输入寄存器分支（`iv[]`）、
   TEX sampler 操作数误当向量渲染、以及 `*n++` 指针自增优先级陷阱。
5. verify_gen 433/433、check_includes 0；clang/gcc 均以 `-std=c17 -Wall -Wextra
   -Werror` 零警告编译；fresh r14 + 脚本逐字节复现；脚本幂等（0 change）。

## 诚实边界（尚未完成）

- **没有写 `mz_vk.c`**：Vulkan 设备/instance/swapchain/render pass/pipeline cache/
  descriptor set/present 接管的 C 代码尚未实现。本机无 Vulkan 设备，只能编译
  验证、无法实跑；按用户"先把翻译器做掉"的范围决策，本轮不碰。
- **没有做动态状态绑定**：r15 的 GLSL 用 kit 的常量/参数 buffer 布局，运行时
  需要把 `mz_draw_state_t` 经 `d3d8_rs_map` 填进 VSC/VSP/PSC/PSP 并绑定纹理——
  这部分属于 mz_vk.c 阶段，到有 Vulkan SDK 的目标机上做。
- 当前 CPU raster 仍是默认路径，GPU 走独立开关（延续 r9 以来两条路径并列设计）。
  r15 之前所有 ARM64 可运行版本行为完全不变。

## 下一步

到有 Vulkan 1.0 SDK/设备目标机：写 `mz_vk.c`，用本轮生成的 SPIR-V 建 pipeline
（shader 模块缓存以 SM2 字节的 FNV key 命名）、按 kit descriptor 布局绑定常量与
纹理、接管 `publish_frame` 做 present。shader 链这一部分现在是现成的。
