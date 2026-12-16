# 渲染后端 Step 6 — fixed-function shader 生成器落地（r14）

日期：2026-12-14
前置：r13（纹理句柄挂接）。本轮不改变任何现有运行时行为。

## 一句话

把 recomp-kit 的 D8→D9 **fixed-function shader 生成器**以 clean-room 方式移植成独立 C11 模块 `mz_shadergen.h/.c`，并用 kit 原始 C++ 代码编译出的 golden vector 做了**逐字节一致性验证**。这是 GPU 路径的核心算法块，此前一直依赖 kit 的 C++ 工程；现在它是我们自己的、可独立编译测试的纯算法。

## 为什么是这个（路线 A 精确化后的第一步）

选 A（复用 kit 渲染算法）后，审计确认 kit 的生成器是纯函数：

- `dx/d3d8_fixed.cpp`（307 行）：`fixed_programs(layout, D9Pipeline&, w, h)` 只读取状态字段，无 guest 指针、无 x86.h、无 runtime 依赖。
- `dx/d3d8_program.cpp`（~200 行）：`fvf_layout()`/`token_layout()` 是纯标准库算法。
- `dx/d3d9_shader.h`（161 行）：纯 opcode/寄存器常量。

三者合起来就是"FVF + 渲染状态 → SM2 顶点/像素着色器字节码"的完整转换，而 Montezuma 主力的 `XYZRHW` 顶点正好走其中最简洁的 transformed 路径（`RCP/MAD/MUL` 三条指令，无需矩阵/lighting/fog）。因此先把它落地，GPU 后端就只剩 Vulkan 设备/管线本身。

## 移植边界（合规）

只复现**公开 D3D9 shader-model 常量**和**有文档的 fixed-function 语义**，不含 kit 的实现文字，不含任何游戏派生数据。头注释与测试中的 golden 字节均由公开算法对合成状态生成。`_research/` 下的 kit 源码副本仅用于本地对照，不进入交付源码包。

## 实现内容

- `src/mz_shadergen.h`：API + opcode/reg 常量 + `mz_sg_layout_t` / `mz_sg_state_t` / `mz_sg_programs_t`。
  - `mz_sg_state_t` 只含 `fixed_programs()` 实际读取的字段（`rs[256]`、`tss[8][33]`、`sampler_tex[16]`、`viewport[4]`、`viewport_set`、`transform[32][16]`），索引与 kit 的 `D9Pipeline` 完全一致，便于后续状态快照直接填入。
- `src/mz_shadergen.c`：
  - `mz_sg_fvf_layout()`：FVF 位 → 顶点声明（D3DVERTEXELEMENT9 字节流），逐位照抄 kit 的判定（`fvf & 14` 位置、NORMAL/PSIZE/DIFFUSE/SPECULAR/TEXn 位与顺序、`type_bytes` 步长表）。
  - `mz_sg_fixed_programs()`：VS/PS 生成，包含 transformed 路径的 RHW→NDC scale/bias、颜色与 texcoord 的 dcl/MOV、每个纹理 stage 的 `argument()`/`combine()`（全部 26 个 opcode 除 22/23）、alpha 测试/specular 附加、末尾自校验。
  - `mz_sg_program_ok()`：结构级解码校验（等价于 kit `program_for(code).ok`），验证字节流可解码到 `OP_END`。
  - `mz_sg_code_key()`：FNV-1a 着色器 key（与 kit `code_key` 一致）。
- `test_shadergen.c`：独立测试（不依赖 SDL2/Vulkan），含 golden vector。
- `tools/patch_shadergen.py`：r13→r14 幂等补丁脚本，自包含上述三个文件内容 + CMake 源文件列表加行。
- `CMakeLists.txt`：`MAIN_SOURCES` 增加 `src/mz_shadergen.c`。

## 验证

1. **golden 逐字节一致**：用 clang++ 编译 kit 原始 `d3d8_program.cpp` + `d3d8_fixed.cpp` + `d3d9_shader.cpp` 生成参考输出（合成状态：FVF `0x144` = XYZRHW|DIFFUSE|TEX1，viewport 640×480，stage0 modulate 采样）。我们的 C 实现输出：
   - 顶点声明 32 字节，与 golden 完全一致；
   - VS **272 字节**，与 golden **逐字节一致**；
   - PS **232 字节**，与 golden **逐字节一致**；
   - VC/PC 常量表一致。
2. 自建解码校验接受生成的 VS/PS，拒绝被截断的流。
3. 7 种 FVF 组合 accepted/rejected 断言（0x144/0x244/0x344/0x444/0x44/0x1d2/非法组合）。
4. `verify_gen` 433/433；`check_includes` 0；clang 与 gcc 均以 `-std=c17 -Wall -Wextra -Werror` 编译新模块通过。
5. `tools/patch_shadergen.py --dry-run` 幂等；从 pristine r13 + 脚本重建的四个文件与工作树逐字节一致。
6. CMake configure 已解析含新文件的 `MAIN_SOURCES`（本机因缺 SDL2 dev 在依赖检查处停止，与改动无关）；新模块按项目 C17 flags 独立编译零警告。

## 仍未做（诚实边界）

- **Vulkan 后端本身**：本机无 Vulkan SDK/头文件/glslc，设备/swapchain/pipeline/纹理上传代码无法在此编译验证，故未写入本轮。需在目标 ARM64 Linux 机（或有 SDK 的环境）进行。
- **kit shader 生成器的完整对照**：本轮 golden 覆盖 transformed 主路径（Montezuma 绝大部分绘制）。非 transformed（XYZ + 矩阵）路径的 golden 可在接入时按需补。
- GPU 后端接入方式：延续 r9 的并列路径设计——`MONTEZUMA_RENDER_BACKEND` CPU/trace 继续作为对照，GPU 走独立开关，默认字节输出不变。

## 下一步

目标机装 Vulkan SDK 后：写 `mz_vk.c`（VkInstance/Device/Surface/Swapchain、从 `mz_draw_cmd_t` 生成顶点缓冲、调用 `mz_sg_fixed_programs` 产出 VS/PS、pipeline 缓存、present 接管），并把 `mz_draw_state_t` 经 `d3d8_rs_map` 填入 `mz_sg_state_t`。
