# B 路线第五步：把纹理句柄表接入 shim 生命周期

日期：2026-12-14。基于 r12（`montezuma-arm64-source-20261214-r12-addrtable.tar.gz`）。
**运行时行为默认完全不变**：不碰 lift / EH / CPU raster / trace 摘要 / 现有 Linux 画面。
本步只把 r12 建好的纹理句柄表从「接口就绪、无人调用」变成「由真实 D3D8 生命周期事件喂养」。

## 做了什么

### 1. `mz_tex_touch()`：原地写像素时递增 revision

r12 的 `mz_tex_register()` 只在 **元数据**（pixel_va / 尺寸 / pitch / bpp / fmt）变化时递增
revision。但游戏有两条「像素字节被就地重写、元数据不变」的路径，GPU 后端必须知道要重传：

- `IDirect3DTexture8::UnlockRect` —— 游戏 LockRect 拿到像素指针、写入、再 Unlock；
- `dv_UpdateTexture` —— 把 D3DPOOL_MANAGED 的像素拷进 D3DPOOL_DEFAULT 目标纹理。

新增 `void mz_tex_touch(uint32_t guest_va)`：查表命中就把该条目的 `revision++`，未知 VA 静默 no-op。
id 不变，只有 revision 变 —— 这正是 GPU 后端判断「要不要重传纹理」的信号。

### 2. 四处生命周期挂接（全部经 `textrack_on()` 门控）

`montezuma_d3d8.c` 新增四个静态 helper，均由 `MONTEZUMA_TEXTRACK` 环境变量控制
（进程内只 `getenv` 一次并缓存）。默认不设该变量时，每个 helper 立即返回 —— 默认运行
路径与 r12 逐字节一致。

| 挂接点 | 调用 | 语义 |
|---|---|---|
| `dv_CreateTexture` | `textrack_create(t, surf)` | 新建纹理：用 level-0 surface 的像素 VA / 尺寸 / pitch / bpp / fmt 注册，拿到稳定 resource id |
| `dv_UpdateTexture` | `textrack_touch(dstT)` | 目标纹理像素被拷贝重写 → revision++ |
| `tx_UnlockRect` | `textrack_touch(A32(0))` | `this` 是纹理对象 VA，Unlock 表示像素写入完成 → revision++ |
| `d3res_Release` | `textrack_release(s, n)` | 该函数为 Surface/VB/SwapChain/Texture 共用；**仅当 `n==0` 且对象确为 K_TEXTURE8** 时才 invalidate |

一个编写期发现并修正的语义 bug：初版 `textrack_release` 在**每次** Release 都 invalidate，
这会把 refcount 3→2（纹理仍然存活）的条目错误删除。修正为只在 refcount 归零时删除。
id 不复用，所以 Release 后新建的纹理拿到新 id，不会让在途命令里的旧 id 别名到新纹理。

### 3. `MONTEZUMA_TEXTRACK` 诊断

`publish_frame()` 里，第 2 帧和之后每 600 帧打印一次
`[textrack] frame=N entries=M max_id=K collisions=C`。
作用：在 ARM64 目标机上无需 GPU 后端即可证明表确实被真实生命周期事件喂饱
（entries 应随纹理创建增长、max_id 单调递增、collisions 很低）。

挂接保持 **observe-only**：helper 只做宿主侧 C 记账，不读写 guest 内存、不改任何像素，
CPU raster 和 trace 摘要不受影响。GPU 后端尚未接入，画面与 r12 完全相同。

## 为什么这样做

审计报告（`ABI-AUDIT-RECOMP-KIT.md` 第五轮修正）确认：kit 的 `HostD9Draw.sampler_texture[]`
要的是小整数 resource id，而我们的 shim 传的是 guest COM 对象 VA。句柄表是两者之间的桥。
r12 把表的接口和算法做对了但没人调用；本步把它接到真实事件上，让后续 GPU 后端可以直接
`mz_tex_resource_id(cmd.st.texture)` 拿到 id、用 `mz_tex_find()` 的 revision 决定是否重传。

## 验证

- 独立测试 `test_r13.c`（绕开本机缺的 SDL2）：`touch()` 的 revision 语义（含未知 VA no-op）、
  register 幂等、refcount 语义的生命周期模拟、invalidate + 墓碑链 + id 不复用 + 探针链完整性
  —— 全过（`ALL PASS (0 failures)`）。
- 修正 release bug 后重跑：`verify_gen` **433/433**、`check_includes` **0 问题**；
  `montezuma_d3d8.c` 与 `mz_tex_handle.c` 的 `clang -fsyntax-only` 0 error（仅 1 个既有 `-Wcomment` 警告）。
- 补丁脚本 `tools/patch_tex_hooks.py` 幂等：10 处改动全部 marker 守卫，二次 dry-run 0 change。
- fresh r12 + 脚本逐字节复现工作树（3 个文件 cmp 全 IDENTICAL）；
  行尾保持（`montezuma_d3d8.c` / `mz_tex_handle.c` / `mz_tex_handle.h` = LF，CMakeLists 未改 = CRLF）。
- 独立补丁 `tex-hooks-step5.patch`（145 行 10 hunk / 3 文件）对 pristine r12 `patch --binary -p1`
  实打通过，结果与工作树逐字节一致。

## 交付物

- `montezuma-arm64-source-20261214-r13-texhooks.tar.gz`（70 MB）
- `tex-hooks-step5.patch`：本步独立 unified diff（相对 r12）
- `patch_tex_hooks.py`：幂等补丁脚本（也在源码树 `source/tools/` 内）
- `test_r13.c`：独立验证测试（仅 work/，不进源码树）
- 本文档（也在源码树根）

## 下一步（GPU 接地仍待做）

1. ARM64 目标机开 `MONTEZUMA_TEXTRACK=1` 跑一遍，确认 `[textrack]` 的 entries/max_id/collisions 合理
   （纹理数应接近游戏的 ~149 张，collisions 应很低），并确认 refcount 归零时条目被正确回收。
2. 决定 GPU 接法：链接 kit 的 C++ 子库复用 `prepare_draw()`，还是自实现 D8→D9 fixed shader。
   前者要处理裸 C shim ↔ kit C++ ABI，后者要自己生成 vs/ps —— 审计报告已列出两者的字段契约。
3. 接 kit 的 host + 打包（macOS / iOS / Android / 新 Linux），复用 `SPIRV-Cross`/Metal/Vulkan 后端。
