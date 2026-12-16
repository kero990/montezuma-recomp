# r18 — 把 Vulkan 后端挂到 D3D8 shim 上

## 目标与结果

把 r17 的离屏 Vulkan 渲染器变成游戏可选的真实渲染路径：

- `MONTEZUMA_RENDER_BACKEND=vkprobe`：游戏运行时导出所有实际用到的 SM2 + GLSL；
- `tools/mk_vk_shaders.py`：用 glslangValidator 把 GLSL 编成 SPIR-V 缓存；
- `MONTEZUMA_RENDER_BACKEND=vk`：把三角形绘入缓存的 frame target，读回后合成进 shim 的后备缓冲，由原有 SDL blit 呈现。

默认构建完全不变：CPU 光栅仍是唯一渲染器；只有 `-DMONTEZUMA_VK=ON` 才把 `mz_vk.c` 加进目标，且 `MZ_WITH_VK` 只定义在适配器那一个源文件上，避免 432 个生成单元重新编译（本机 gcc 15 在改 flags 后偶发 ICE）。

## 改动

| 文件 | 变化 |
| --- | --- |
| `src/mz_vk_backend.h/.c` | 新文件：渲染后端适配器。状态→SM2→key→SPIR-V 缓存查找→顶点/常量/纹理上传→`mz_vk_frame_draw`。 |
| `src/mz_vk.h/.c` | 新增 `mz_vk_frame_begin/frame_draw/frame_end`；LOAD 型 render pass；采样器缓存；viewport/scissor 保持动态。 |
| `src/mz_shadergen.h/.c` | 新增 `mz_sg_program_key()`（VS+PS 组合 FNV key）。 |
| `src/mz_sm2glsl.c` | 实现 `MZ_OP_M4X4`（非变换路径的 world·view·projection）；生成缓冲改有界拷贝，`-Werror` 干净。 |
| `src/d3d8_render.h/.c` | 新增 `mz_render_clear()`/`mz_render_clear_color()`，把 D3DCLEAR_TARGET 颜色传给 GPU 后端。 |
| `src/montezuma_d3d8.c` | `hle_d3d8_init` 注册 vk 后端；`dv_Clear` 记录 clear 色。 |
| `vendor/win32hle/guest_mem.c` | WSL1 上 0x100000000000 的 4 GB 预留改为带回退，否则游戏起不来。 |
| `CMakeLists.txt` | `MONTEZUMA_VK` 选项；`MZ_VK_INCLUDE`；`MZ_WITH_VK` 只作用于适配器。 |
| `tools/mk_vk_shaders.py` | GLSL→SPIR-V 缓存编译器。 |
| `tools/patch_vk_backend.py` | r18 幂等脚本（13 个文件，自包含；二次运行 0 变更）。 |

## 关键正确性修复（调试过程中逐一抓出）

1. **非变换 FVF 没喂矩阵**：`mz_sg_state_t.transform[24]/[2]/[3]` 原来全零，M4x4 输出恒为零。现在把 `cmd.mvp`（world·view·projection，行主序）放进 projection，world/view 置单位阵。
2. **顶点没按声明打包**：游戏实际 FVF 是 `0x242`（XYZ + DIFFUSE + TEX2，stride 32），不是早期假设的 `0x144`（28 字节）。现在按 `mz_sg_layout_t.attr[]` 的 type/usage/offset 写字节，顶点保持世界坐标，由 VS 做投影。
3. **顶点颜色 swizzle**：D3DCOLOR 在内存里是 B,G,R,A；VSP.bgra.x 按属性寄存器置位，让生成的 VS 用 `.bgra` 还原成 R,G,B,A。
4. ** fortified memset 溢出**：`verts[64]` 装不下 32×3 字节，程序直接 abort；改 512 字节。
5. **纹理转换目标指针不前进**：整行 1024 像素写到同一地址，只有每行最后一个像素留下，画面几乎全黑；改成 `dst[x*4+k]`。
6. **alpha 被当覆盖率**：D3D 纹理 alpha 为 0 但颜色实心，旧合成逻辑跳过全部像素。现在 GPU target 用 D3DCLEAR_TARGET 的颜色初始化，读回后整帧按不透明合成（alpha 混合已在 GPU 端完成）。

## 验证

- WSL1 lavapipe（llvmpipe LLVM 22.1.2）：`MONTEZUMA_RENDER_BACKEND=vk` 跑到 frame 287、24622 次提交，**全部走 GPU 后端，CPU 回退 0、缓存未命中 0**；命中 2 组 shader。
- 同一帧（frame 3起连续四帧）与 CPU 光栅 PPM 对照：视觉一致（标题界面完整正确）；平均每通道绝对差 11.56/255。差异来自采样/合成细节，未追求逐字节一致。
- 离屏测试 `test_vk_offscreen`：`fails=0`（30 项，Windows AMD + WSL lavapipe、两种 Y 翻转路径）。
- 单元测试：`test_shadergen`、`test_sm2glsl` 全过；`mz_sm2glsl.c`、`mz_vk.c` 在 `-Wall -Wextra -Werror` 下干净。
- `tools/verify_gen.py` 433/433、`tools/check_includes.py` 0 问题；所有新增文件行尾 LF。
- 本机 gcc 15 偶发 ICE / 链接产物字符串表损坏：用 `-j1`、限定宏定义到单文件、必要时删掉二进制重链解决；与源码逻辑无关。

## 使用方法

```sh
# 默认（CPU 光栅，无需 Vulkan 头文件）
./build-native.sh

# GPU 后端
cmake -B build-vk -DMONTEZUMA_VK=ON -DMZ_VK_INCLUDE=/path/to/Vulkan-Headers/include ...
cmake --build build-vk -j1

# 第一次：导出 shader
MONTEZUMA_RENDER_BACKEND=vkprobe MONTEZUMA_VK_SHADERDIR=/tmp/vkshaders ./montezuma game.exe
python3 tools/mk_vk_shaders.py --dir /tmp/vkshaders --out /tmp/vk_shaders.bin --glslang /usr/bin/glslangValidator

# 之后：用 GPU 渲染
MONTEZUMA_RENDER_BACKEND=vk MONTEZUMA_VK_CACHE=/tmp/vk_shaders.bin ./montezuma game.exe
```

## 边界

- 仍是离屏渲染 + 读回 + 合成，没有 swapchain/present/窗口化；每帧每三角形一次 submit + fence 等待，功能优先、不追求性能。
- 纹理每次 draw 重传（只按尺寸复用 image）；单线程前提；没有深度测试、cull、完整 tss 驱动。
- glslangValidator 仍是构建/离线工具，运行时不需要。
- 缓存文件与游戏资源一样不放进仓库；shader 缓存由使用者在自己机器上生成。
