# 工具链使用说明（TOOLCHAIN）

本文把「原版 Windows 游戏 EXE → 静态重编译 → 胶水层 → Linux / Android / iOS 打包 → CI 发布」
这条链路整理成可复用的操作说明，供同类游戏移植直接调用。游戏相关输入（EXE、生成树、
游戏资源）全部不入库；仓库只提供工具、胶水层与构建/打包脚本。

**适用范围**：32 位 x86 Windows PE，VC6/静态 CRT，DirectX 8（或 DirectDraw/GDI），
BASS / DirectSound 音频，无壳、非 .NET。换游戏时按第 6 节替换「按游戏定制」的文件即可。

---

## 1. 总览

```
用户自备的原版 EXE
   │  tools/recompile.sh   （pcrecomp lift + capstone）
   ▼
src/game/recomp/gen/       生成树：recomp_funcs.h / recomp_dispatch.c / split/*.c
   │
   │  CMakeLists.txt 把 生成树 + 胶水层(src/、vendor/win32hle/) + SDL2/Vulkan 一起编译
   ▼
┌ Linux x64/arm64 ── tools/build_linux_glibc228.sh（debian:10，glibc 2.28 基线）
├ Android arm64 ──── tools/build_sdl_android.sh + tools/build_android.sh（NDK r27c + Gradle）
├ iOS arm64 ──────── tools/build_sdl_ios.sh（含 patch_sdl2_ios.py）+ MoltenVK 1.4.2 + Xcode
└ .github/workflows/ci.yml（四平台构建 + tag 发布 Release）
```

三层代码各管一段：

| 层 | 位置 | 职责 | 复用性 |
|---|---|---|---|
| 生成树 | `src/game/recomp/gen/` | 机器翻译出来的 guest 函数（C，`-O0`） | 每游戏生成 |
| 胶水层 | `vendor/win32hle/`、`src/` | Win32/D3D8/BASS/DirectDraw 宿主实现、D3D8→CPU/Vulkan 渲染、平台抽象、入口 | 大部分通用，按游戏替换若干文件 |
| 打包层 | `platform/`、`tools/`、`cmake/`、`.github/` | SDL 栈、Android/iOS 壳、构建脚本、CI | 基本通用，改包名/图标/版本 |

---

## 2. 阶段一：反编译与生成树

### 2.1 前置依赖（均不随仓库分发）

| 输入 | 版本/来源 | 说明 |
|---|---|---|
| 原版游戏 EXE + `Data/` + `Music/` + `bass.dll` | 用户自备 | 本作放 `assets/`，用 `tools/check_game_data.sh` 检查 |
| [pcrecomp](https://github.com/sp00nznet/pcrecomp) | 与树配套的版本 | 把 x86 翻译成 C 的 lifter（MIT）；本仓库测试过的生成树见 `MANIFEST.sha256` |
| Python 3 + `capstone` | — | pcrecomp 的唯一 Python 依赖 |
| SDL2 / SDL2_ttf | 桌面：发行版包；移动端：脚本自建 2.30.11 | 窗口、输入、音频、字体 |
| Vulkan | 桌面：Vulkan-Headers 1.3.296 + 运行期 `libvulkan.so.1`（dlopen）；Android：NDK 自带头 + 系统 loader；iOS：MoltenVK 1.4.2 静态库 | 仅 `MONTEZUMA_VK=ON` 时需要 |

### 2.2 一条命令

```sh
tools/recompile.sh [--exe PATH] [--pcrecomp PATH] [--force]
```

| 步骤 | 脚本 | 做什么 | 不做的后果 |
|---|---|---|---|
| 校验 EXE SHA-256 | `recompile.sh` 内 | 固定地址补丁只对特定构建有效 | 换版本地址漂移，补丁打空 |
| lift | pcrecomp | EXE → `gen/recomp_NNNN.c`（约 40 个、总计 ~340 MB，约 5 分钟） | — |
| 切分 | `split_gen.py` | 按函数边界切成 ~410 个 `split/recomp_XXXX_YY.c` | gcc 在 79 MB 单 TU 上 ICE |
| setjmp 垫 | `patch_jmp.py` | 给调用 guest `_setjmp3` 的函数加 longjmp 落地垫 | guest longjmp 落不回函数中间 |
| EH 垫 | `patch_eh.py` | 给含 MSVC catch funclet 的宿主函数加落地垫 | 捕获到的 C++ 异常无法恢复 |
| 手工 lift 入表 | `patch_dispatch.py` | 从 `src/montezuma_patch.c` 读出 `sub_XXXXXXXX` 声明，写进 `recomp_funcs.h`/`recomp_dispatch.c` 并重算 `recomp_dispatch_count` | `ICALL: unresolved` |
| 校验 | `verify_gen.py` | 逐文件对比 `MANIFEST.sha256`（`412/412 match`） | 不可信的树可能“能进菜单、进关卡就崩” |

所有补丁脚本**幂等**，按 guest VA 在 `split/` 中定位（`_genpatch.py`），不写死文件名；
CI 恢复缓存后会再跑一次 `patch_eh.py` + `patch_dispatch.py`。
已知回归：新版 pcrecomp 会在 `0x004029A7` 多插 15 行 `_flag_a/_flag_b` 标志快照，导致进关卡后
在 EH 路径解引用空指针（`patch_lift.py` 是这一处回归的专用回退；详见 `docs/RECOMPILED_CODE.md`）。

| 脚本 | 换游戏时要改的部分 |
|---|---|
| `recompile.sh` | `KNOWN_SHA`、EXE/输出路径、调 pcrecomp 参数 |
| `split_gen.py` | 规则通用（按 `--split N` 切分） |
| `patch_jmp.py` / `patch_eh.py` | 脚本头部 `SITES`/VA 表（本作 3 处 jmp + 1 处 EH） |
| `patch_dispatch.py` | 通用（读 `montezuma_patch.c`） |
| `patch_lift.py` | 本作/本版 pcrecomp 专用，可删 |

---

## 3. 阶段二：中间胶水层

### 3.1 执行模型与 ABI（`recomp_types.h` + `vendor/win32hle/host_lite.c`）

- **guest 是 32 位语义**：x86 寄存器是全局 `uint32_t`（`g_eax`/`g_ecx`/`g_esp`…），访存
  `ADDR(va) = va + RECOMP_MEM_BASE`。宿主必须 64 位，但架构任意（x86_64/aarch64/…）。
- **guest 内存**：默认把 4 GB 映射在 16 TiB（`MONTEZUMA_MEM_BASE`）；Android 等 39 位 VA
  内核以及 iOS 默认 `MONTEZUMA_DYNAMIC_MEM=ON`，运行期选基址（语义一致，每次访存多一次加载）。
- **HLE shim ABI**：每个 Win32 导入是 `void(void)` 的 C 函数；进入时 `g_esp` 指向
  `[ret][arg0][arg1]...`，用 `A32/APTR/ASTR` 取参，用 `RET(v,n)/RETV(n)/RETP(p,n)` 返回并弹栈。
  `n` 是 stdcall 被调方弹的参数个数（**含 this**）。写错会栈漂移，用
  `-DMONTEZUMA_RET_CHECK=ON` 可在每次 `ret` 抓到。
- **宿主↔guest 调用**：`hle_call_guest(va, nargs, args)` 调 WndProc/线程/定时器；
  `mach_enter/leave` 串行化全局寄存器文件，`hle_block_begin/end` 在阻塞等待期间让出机器锁。
- **guest → 宿主指针**：`hle_ptr(va)` / `hle_va(p)`；交给 guest 的结构体必须放在 guest 内存
  （`hle_alloc`/`hle_scratch`），不能是 host `malloc` 或栈。

### 3.2 win32hle：Win32 子集的宿主实现（`vendor/win32hle/`）

| 模块 | 文件 | 内容 | 换游戏 |
|---|---|---|---|
| 内核/启动 | `host_lite.c` `host.c` `kernel32.c` `kernel32_ext.c` `kernel32_crt.c` | 寄存器文件、机器锁、TIB、句柄表、文件/内存/线程/同步、CRT 启动→WinMain | 通用 |
| PE 与模块 | `pe_loader.c` `module.c` | 按 VA 映射镜像数据/资源、模块列表、`LoadLibrary`、资源读取 | 通用（按 EXE 格式） |
| 路径 | `hle_path.c` | Windows 路径→宿主路径（盘符映射、大小写不敏感、overlay） | 通用 |
| 窗口/消息 | `user32.c` `screen.c` `present.c` | 窗口类/消息队列/对话框/菜单/输入映射；SDL2 开窗、呈现、键鼠→`WM_*` | 通用 |
| GDI | `gdi32.c` `gdidc.c` | DC、位图、DIB、字体（SDL2_ttf）、`StretchBlt` 等 | 通用 |
| DirectDraw | `ddraw.c` + `d3d_raster.c` | 软件表面/翻转；CPU 光栅器 | 通用 |
| DirectInput | `dinput.c` | 键鼠→系统输入 | 通用 |
| 音频 | `bass.c` `dsound.c` `winmm.c` `stb_vorbis_impl.h` | BASS 1.x→SDL2 混音器（Ogg/RIFF 解码）；DirectSound/WinMM→SDL audio | 按游戏用的库取舍 |
| 其他 | `wsock32.c` `ole32.c` `advapi32.c`（注册表/COM） `lz32.c` `storage.c` `mss.c` `bink.c` | 按需 HLE | 按导入表取舍 |
| 异常 | `eh32.c` | 从 `fs:[0]` 链和 MSVC FuncInfo 分发 `RaiseException(0xE06D7363)` | 通用 |
| 自测 | `*_selftest.c` | 各模块独立可执行的回归测试（不参与主目标） | 通用 |

**启动顺序**（`src/main.c`）：
`mz_platform_log_init` → 移动端默认 `MONTEZUMA_RENDER_BACKEND=vk` → `recomp_host_init()`
（注册全部 shim）→ `crash_trace_install()` → `eh32_init()` + `recomp_eh_jump_hook` →
`hle_d3d8_init()` → 设定 `hle_screen_gl`（`MONTEZUMA_GL=1/2` 或 `vk` 后端自动=2）→
`mz_platform_game_exe()`（取资源路径/弹导入）→ `hle_screen_open()` → `enter_game_dir()`
（chdir 到 EXE 目录并设 `C:` 映射）→ `recomp_host_boot[_permissive](exe)` → `recomp_host_run()`。

宽松绑定 `HLE_BOOT_PERMISSIVE=1`（默认）：未实现导入绑定为首次调用时自报名字的 stub，
`HLE_TRACE=1`/`*TRACE` 打开对应日志，按第 3.5 节逐个补齐。

### 3.3 图形桥：D3D8 → 渲染抽象 → CPU / Vulkan

```
guest D3D8 调用
  │ src/montezuma_d3d8.c        设备/资源/状态/Draw/设备光标；组 mz_draw_cmd_t
  │   + d3d8_rs_map.c           D3DRS/D3DTSS/采样器状态映射
  │   + mz_vtx_repack.c         解码顶点 → FVF 原始字节
  │   + mz_tex_handle.c         guest 纹理 VA → 资源 id / revision
  │   + mz_tex_fmt.c            D3D 像素格式 → RGBA8
  ▼
src/d3d8_render.c 注册表（mz_render_submit/frame/present；未注册后端 = CPU 回退）
  ├─ CPU 光栅         vendor/win32hle/d3d_raster.c（默认，先跑通用）
  ├─ trace 观测后端   src/mz_trace.c（只记录，不输出）
  ├─ OpenGL           MONTEZUMA_GL=1
  └─ Vulkan 1.0       src/mz_vk_backend.c → src/mz_vk.c（MONTEZUMA_RENDER_BACKEND=vk）
        └─ 着色器链：mz_shadergen（固定管线状态→SM2 字节码）→ mz_sm2dec → mz_sm2glsl → GLSL
                     → glslang（离线）→ SPIR-V 缓存 MZVKSHD1 → src/mz_vk_embed.c 内置
```

要点：

- **SPIR-V**：`MONTEZUMA_RENDER_BACKEND=vkprobe` 从真实游戏导出 SM2/GLSL；`tools/mk_vk_shaders.py`
  用 glslang 编成 `vk_shaders.bin`；`tools/embed_vk_cache.py` 生成 `src/mz_vk_embed.c` 内置到二进制，
  运行期不再依赖 glslang。外置 `MONTEZUMA_VK_CACHE` 优先于内置。
- **Vulkan 渲染器**（`mz_vk.c`）：Vulkan 1.0 基线；整帧**一次命令提交、一个 render pass**；
  per-frame UBO/VBO/stage arena；4 个 dynamic UBO 偏移 + `(sampler,view,ubo)` 缓存 descriptor set；
  64 槽 GPU 纹理缓存（按 `key,w,h`，同帧只传一次，LRU 驱逐）；驱逐时先删掉
  `ds_cache` 里引用该 `VkImageView` 的条目（新 view 可能复用同一句柄地址，否则会命中
  指向已销毁图像的 descriptor set，软件 Vulkan 的 JIT 采样直接段错误）；CPU 侧转换缓存
  32 槽（游戏一帧用 20+ 张纹理，12 槽会每帧重建 key 并反复上传）；`mz_vk_draw_t.vs_key/ps_key` 预计算；
  present 走 `VK_KHR_surface`+`VK_KHR_swapchain`（Android 用 `VK_KHR_android_surface`，iOS 用
  `VK_EXT_metal_surface`）。**不做预旋转**：`preTransform = IDENTITY`、extent 取
  `currentExtent`，内容按当前方向绘制、由合成器旋转（Android 上固定横屏时 `currentTransform`
  是 ROTATE_90/270，照抄进 `preTransform` 又没预旋转内容，画面会横倒/细长）。**present 等比 letterbox**：`sc_picture_rect()` 把 `frame_w×frame_h`
  按宽高比 fit 进 swapchain extent，先 `vkCmdClearColorImage` 清黑再按图片矩形 blit（与 swapchain
  比例一致时不走清黑）；`mz_vk_present_picture()` 把图片矩形 + 表面像素尺寸回传给 `screen.c`，
  `to_game()` 用**表面像素尺寸**换算窗口点、再用图片矩形换算游戏像素（不依赖 swapchain 与
  SDL 窗口尺寸刚好相等，旋转/重建期间触摸也不偏）。CPU 路径 `present()` 同样按 `g_dst` 留黑边。
  `vkWaitForFences` 1 秒超时后继续等待（`VK_TIMEOUT` 重试循环），绝不放弃仍在执行的提交去复位
  命令缓冲/释放帧内瞬态对象（慢速软件渲染器、qemu 模拟的 arm64 等单帧可能超过 1 秒）。
  设备缺失或失败自动回退 CPU 光栅。桌面运行期 `dlopen(libvulkan.so.1)`，
  iOS 用 `MONTEZUMA_VK_LINKED=ON` + `libMoltenVK.a` 静态链接。
- **呈现与输入**（`screen.c`）：`hle_screen_gl=2` 时以 `SDL_WINDOW_VULKAN` 开窗；Vulkan 直接呈现，
  否则 `SDL_RenderCopy` 呈现 CPU 帧缓冲；`hle_screen_pump()` 把 SDL 键鼠/触摸转成 guest 消息；
  移动端开窗后切 `SDL_WINDOW_FULLSCREEN_DESKTOP`，并设横屏提示（`SDL_HINT_ORIENTATIONS`）。
  设备光标（`SetCursorProperties`）走 `hle_screen_hw_cursor` → `SDL_CreateColorCursor`，细节见 `docs/NOTES.md`。

### 3.4 平台抽象与入口（`src/mz_platform.c`、`platform/`）

| 平台 | 游戏文件来源 `mz_platform_game_exe()` | 入口形态 | 日志 |
|---|---|---|---|
| Linux 桌面 | `argv[1]`（`run-game.sh <游戏目录>`） | 普通 `main()` | stderr |
| Android | `external/internal files/game/`；没有则 JNI 调 `GameImporter.java`（说明框→系统目录选择器→后台拷贝） | `libmain.so` 的 `SDL_main`（CMake `SHARED` + `OUTPUT_NAME main`） | `mz_platform_log_init` 转发到 logcat |
| iOS | `$HOME/Documents/` 及 `game/` 与一层子目录；没有则显示原生 UIKit 引导页 `platform/ios/mz_ios_ui.m`（“打开文件 App / 重新检查 / 退出”） | `montezuma.app`，`SDL_main`，UIScene 生命周期 | stderr 重定向到 `Documents/montezuma.log` |

公共约定：安装包/产物**一律不含游戏数据**；Desktop/Android/iOS 共用同一份
`MAIN_SOURCES + HLE_SOURCES + GEN_SOURCES`。SDL 栈导入由 `cmake/PlatformSDL.cmake` 处理
（`MONTEZUMA_SDL2_DIR` 指向 `tools/build_sdl_*.sh` 产出的 prefix）。

### 3.5 诊断开关与自测

| 开关 | 作用 |
|---|---|
| `HLE_D3D8TRACE=1` / `HLE_TRACE=1` / `HLE_FILETRACE=1` / `HLE_MSGTRACE=1` | D3D8 调用参数 / 全部 shim 分派 / 文件打开与解析 / 窗口消息 |
| `HLE_BOOT_PERMISSIVE=1` | 未实现导入→自报名字 stub（默认开） |
| `MONTEZUMA_RENDER_BACKEND=cpu\|vk\|vkprobe`、`MONTEZUMA_GL=1\|2` | 选渲染后端 |
| `MONTEZUMA_PERF=1`（`_EVERY=N`）、`MONTEZUMA_VK_STATS=1` | 分阶段帧耗时/提交数；Vulkan 命中率与逐 draw 耗时（sh/tex/pack/vkdraw） |
| `MZ_VK_DRAWLOG=1` | 逐个三角形打印 fvf/stride/纹理尺寸与 key/程序 key（定位某个绘制引发的崩溃，日志很大） |
| `MONTEZUMA_DUMP=frames.ppm`（`_AT=N`）、`MONTEZUMA_RECTTRACE` | 无显示器时导出第 N 帧 / 记录绘制矩形 |
| `MONTEZUMA_TEXTRACK=1`、`BASS_TRACE=1` / `BASS_DUMP=out.wav` | 纹理 revision 统计；音频日志/导出混音 |
| `NATIVE32_TRACE_EH=1`、`HLE_EXCDUMP=1` | guest C++ EH 命中与恢复；未处理异常信息 |
| `MONTEZUMA_RET_CHECK=ON`（CMake） | 每次 ret 校验返回地址哨兵，抓 HLE 弹参错误 |
| `MONTEZUMA_DEBUG_GEN_FILE=<split 文件名>`（CMake） | 单个生成文件加 `-g1`，崩溃 PC 可 `addr2line` 回 guest VA |

自测：`vendor/win32hle/*_selftest.c`（单独编译运行）；`test_shadergen.c`、`test_sm2glsl.c`、
`test_tex_fmt.c`（golden vector）；`test_vk_offscreen.c`（需 lavapipe + glslang，CI 在 x64 上跑）。
性能基线做法：`Xvfb` + lavapipe + `MONTEZUMA_PERF=1 MONTEZUMA_VK_STATS=1`，`xdotool` 点进游戏后看日志。

---

## 4. 阶段三：全平台构建与打包

### 4.1 Linux 桌面（x86_64 + arm64，glibc 2.28 基线）

- 开发构建：`cmake -B build -DCMAKE_BUILD_TYPE=Release [-DMONTEZUMA_VK=ON -DMZ_VK_INCLUDE=...]`
  → `cmake --build build -j2` → `./build/montezuma <EXE>`（纯 C17，无工具链文件）。
- 发布构建：`tools/build_linux_glibc228.sh --arch x64|arm64` 在 `debian:10` 容器内运行：
  apt 源切到 `archive.debian.org`（官方源已归档）；gcc 8.3 / glibc 2.28；arm64 交叉安装
  `gcc-aarch64-linux-gnu` + buster arm64 SDL2 2.0.9/SDL2_ttf 2.0.15 deb；Vulkan 用
  Vulkan-Headers 1.3.296（loader 运行期 dlopen）；CMake < 3.20 时下载便携版。
- 链接注意：arm64 大 `.text`（~280 MB）会超出 BL ±128 MiB，加 `-Wl,--stub-group-size=-1`；
  `-rdynamic` 让崩溃回溯打印符号；`dlopen` 在 glibc<2.34 需显式 `-ldl`。
- 产物 `montezuma-<arch>.tar.gz`（`montezuma` + `run-game.sh`），CI 校验所需 glibc 符号版本 ≤ 2.28。
  交叉文件 `toolchains/aarch64.cmake` 不要设 `CMAKE_SYSROOT`（见 `docs/NOTES.md`）。

### 4.2 Android arm64（`docs/BUILD-MOBILE.md` 详述）

1. `bash tools/build_sdl_android.sh --ndk <NDK r27c> -j2` → 构建 SDL2 2.30.11 + freetype 2.13.3 +
   SDL2_ttf 2.22.0（API 24）到 `build/android-deps/prefix`（源码经 `ghfast.top` 镜像下载，
   `MONTEZUMA_GH_MIRROR=""` 可直连）。
2. `bash tools/build_android.sh --sdl-dir build/android-deps/prefix -j2`：CMake 用 NDK 工具链编
   `libmain.so`；拷 `libmain.so`、`libSDL2*.so` 到 `jniLibs/arm64-v8a/`；写 `local.properties`；
   `gradlew assembleDebug`。Gradle **不调用 NDK/CMake**（AGP 与 NDK 版本解耦）。
   只要 native 库时加 `--native-only`（无需 SDK/JDK）。
3. 壳与配置：`platform/android/app`（`SDLActivity` 加载 `SDL2`→`main`→`SDL_main`）；Manifest
   `sensorLandscape` + `appCategory="game"` + `resizeableActivity="false"` + 全屏主题 + API 24+ 无权限；
   `SDLActivity.enforceGameOrientation()` 在 **UI 线程**请求 `SCREEN_ORIENTATION_SENSOR_LANDSCAPE`
   （`onCreate`/`onResume`/`onConfigurationChanged`，1 秒限频），对抗 Android 16+ 大屏忽略方向、
   OEM 竖屏兼容模式；`styles.xml` 加 `windowFullscreen` 与
   `windowLayoutInDisplayCutoutMode=shortEdges`；启动图标取自游戏 EXE（`mipmap-*` + v26 自适应）。
   首次启动 `GameImporter.java` 走 SAF 目录选择器导入，**无需存储权限**。
   即使设备仍被系统强制竖屏，Vulkan 画面也等比居中留黑边、触摸坐标与画面一致。
4. 注意：CI 每次生成新的 debug keystore，真机安装前先卸载旧版，否则 `INSTALL_FAILED_UPDATE_INCOMPATIBLE`。

### 4.3 iOS arm64（`docs/BUILD-MOBILE.md` 详述）

1. `bash tools/build_sdl_ios.sh`：下载 SDL2 2.30.11 等源码 → **先应用 `tools/patch_sdl2_ios.py`**
   （给 SDL2 补 UIScene 生命周期：`SDLUIKitSceneDelegate`、`SDL_UIKitGetWindowScene()`、
   窗口/消息框改用 `initWithWindowScene:`）→ 编静态 `libSDL2.a`/`libSDL2main.a` 等到
   `build/ios-deps/prefix`。iOS 26 SDK 强制 UIScene（Apple TN3187），不补会启动即被系统终止。
2. 取 MoltenVK v1.4.2 `MoltenVK-ios.tar`（`include/` + `libMoltenVK.a`）。
3. `cmake -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
   -DCMAKE_OSX_ARCHITECTURES=arm64 -DMONTEZUMA_VK=ON -DMZ_VK_INCLUDE=...
   -DMONTEZUMA_VK_LIB=.../libMoltenVK.a` → `cmake --build build-ios --config Release ...
   CODE_SIGNING_ALLOWED=NO`。
4. 打包：`Payload/montezuma.app` → zip 成 `Montezuma-ios-unsigned.ipa`（巨魔 TrollStore 直接装，
   会自动伪签名）。
5. 资源与配置：`platform/ios/Info.plist.in`（`UIApplicationSceneManifest`、
   `CFBundleIconName=AppIcon`、`UIFileSharingEnabled`+`LSSupportsOpeningDocumentsInPlace`、仅横屏、13.0）；
   图标 `platform/ios/Assets.xcassets/AppIcon.appiconset`（全套 iPhone/iPad + 1024，Xcode `actool`
   编成 `Assets.car`，CMake 设 `ASSETCATALOG_COMPILER_APPICON_NAME`）；`platform/ios/mz_ios_ui.m`
   导入引导 + 日志（ARC）；强制 `MONTEZUMA_VK_LINKED=ON` + `MZ_IOS=1`。

### 4.4 版本与发布约定

- 未跑通前只发预发布：默认 `MONTEZUMA_VERSION=0.1.3-pre.N`，tag `v0.1.3-pre.N`；
  启动第一行打印 `[montezuma] version ...`。Android `versionName` 取版本，`versionCode` 取提交数；
  iOS `CFBundleShortVersionString` 取 `-DMONTEZUMA_VERSION`。
- Release 资产：`Montezuma-android-arm64-debug.apk`、`Montezuma-ios-unsigned.ipa`、
  `montezuma-linux-x86_64.tar.gz`、`montezuma-linux-arm64.tar.gz`、`SHA256SUMS.txt`。
  国内可经 `https://ghfast.top/https://github.com/<repo>/releases/download/<tag>/<file>` 下载。

---

## 5. 阶段四：CI（`.github/workflows/ci.yml`）

| job | runner | 内容 |
|---|---|---|
| `deps` | ubuntu-latest | 从 WebDAV 拉 `gen.tar.gz` 解到仓库根，按 `MANIFEST.sha256` 哈希存 Actions cache |
| `linux` | ubuntu + `debian:10` 容器 | 矩阵 x64 / arm64：恢复 cache → 重跑 EH/dispatch 补丁 → `build_linux_glibc228.sh` → 校验 glibc 上限 → x64 跑 `test_vk_offscreen`（lavapipe + glslang） |
| `android` | ubuntu-latest | 恢复 cache → JDK 17 / SDK 34 / build-tools 34 / NDK r27c（缓存）→ `build_android.sh` → APK artifact |
| `ios` | macos-latest | 恢复 cache → `build_sdl_ios.sh` → MoltenVK 1.4.2 → Xcode 无签名 app → ipa artifact |
| `release` | ubuntu-latest | 仅 `v*` tag：汇总四平台产物发 GitHub Release；tag 含 `-` 自动标 pre-release |

Secrets：`WEBDAV_URL` / `WEBDAV_USER` / `WEBDAV_PASS`（仅冷缓存 `deps` 需要）；仓库需开
Workflow read/write 权限供 `release` 创建 Release。触发：push main/master 或手动只构建不发布。

---

## 6. 复用到新游戏：清单

### 6.1 直接复用（不改或只改常量）

- `tools/`：`recompile.sh`（改 SHA/路径）、`split_gen.py`、`patch_dispatch.py`、`verify_gen.py`、
  `check_game_data.sh`、`build_sdl_android.sh`、`build_sdl_ios.sh`、`patch_sdl2_ios.py`、
  `build_android.sh`、`build_linux_glibc228.sh`、`mk_vk_shaders.py`、`embed_vk_cache.py`、`ci_deps.sh`
- `vendor/win32hle/`：`host_lite.c`、`pe_loader.c`、`module.c`、`hle_path.c`、`kernel32*.c`、
  `user32.c`、`gdi32.c`、`gdidc.c`、`screen.c`、`present.c`、`eh32.c`、`guest_mem.c`、`win32hle_selftest` 等
- `src/` 通用件：`d3d8_render.[ch]`、`d3d8_rs_map.[ch]`、`mz_vtx_repack.[ch]`、`mz_tex_fmt.[ch]`、
  `mz_tex_handle.[ch]`、`mz_shadergen.[ch]`、`mz_sm2dec.[ch]`、`mz_sm2glsl.[ch]`、`mz_vk.[ch]`、
  `mz_vk_backend.[ch]`、`mz_perf.[ch]`、`crash_trace.c`、`mz_platform.[ch]`
- `platform/`、`cmake/PlatformSDL.cmake`、`.github/workflows/ci.yml`（改包名、图标、版本、仓库名）

### 6.2 按游戏替换/新增

| 文件/位置 | 要改什么 |
|---|---|
| `tools/recompile.sh` 常量、`patch_jmp.py`/`patch_eh.py` 的 VA 表、`src/montezuma_patch.c` | 本游戏 EXE 的 SHA、setjmp/EH 位置、手工 lift 函数 |
| `src/main.c` | 窗口标题、`enter_game_dir` 逻辑、启动顺序微调、`hle_d3d8_init` 等初始化调用 |
| `src/montezuma_d3d8.c`（及 `src/montezuma_jmp.c`） | 游戏用的 D3D8 方法子集与细节（设备光标、表面、FVF 等），其余复用 `d3d8_render` 抽象 |
| `vendor/win32hle/` 中按导入表取舍的模块 | 游戏用到的 DLL 才需要（如 BASS / DirectDraw / DirectSound / wsock / mss / bink）；缺的导入按 `HLE_BOOT_PERMISSIVE` 自报名字逐个补 |
| `src/mz_platform.c` | 包名/目录名、导入提示文案、Android JNI 类名、iOS 文档路径 |
| `platform/android/` | `applicationId`、`AndroidManifest`、`strings`、图标资源（从新 EXE 提取）、`GameImporter.java` 常量 |
| `platform/ios/Info.plist.in`、`Assets.xcassets`、`mz_ios_ui.m` | Bundle ID/名称/版本、图标集（重新生成全套尺寸）、引导文案 |
| `CMakeLists.txt` | `MONTEZUMA_VERSION`、`RECOMP_MEM_BASE`（可沿用）、源文件列表；新增通用件时加入 `MAIN_SOURCES` |

### 6.3 推荐实施顺序（bring-up）

1. **生成树**：备齐 EXE + pcrecomp → 改 `recompile.sh` 校验值/VA 表 → `recompile.sh --force` 跑出
   可编译的树 → `verify_gen.py`。
2. **Host 启动**：`cmake -B build && cmake --build build -j2`；无窗口/`HLE_BOOT_PERMISSIVE=1`
   跑到第一个未实现导入，按 `HLE_TRACE=1` 日志补 shim；用对应 `*_selftest` 验证。
3. **先看画面**：默认 CPU 光栅跑通全流程（逻辑→GDI/D3D8→帧缓冲→SDL 呈现），用
   `MONTEZUMA_DUMP` 确认画面。
4. **GPU 后端**：`MONTEZUMA_RENDER_BACKEND=vkprobe` 导 shader → `mk_vk_shaders.py` →
   `embed_vk_cache.py` → `MONTEZUMA_RENDER_BACKEND=vk`；用 `MONTEZUMA_PERF/VK_STATS`
   看每帧提交数与逐 draw 耗时。
5. **平台化**：`build_sdl_android.sh` + `build_android.sh`；`build_sdl_ios.sh` + Xcode；
   `mz_platform_game_exe` 导入流程；图标/全屏/横屏。
6. **CI 发布**：配 WebDAV secrets，推 `vX.Y.Z-pre.N`，用 `ci_status`/日志确认四平台绿后真机复测。

---

## 7. 踩坑速查

- **大 TU**：原始生成文件几十 MB，gcc 15 会 ICE；必须 `split_gen.py`，生成树固定 `-O0`
  （`MONTEZUMA_LIFT_OPT` 可试 `-O1/-O2`，但翻译代码含大量 UB，需完整通关验证）。
- **MSVC C++ EH**：lifter 把 catch funclet 内联进宿主函数，funclet 本身未注册 —— 需要
  「`montezuma_patch.c` 手写 funclet + `patch_eh.py` 落地垫」两步；其余未处理的 catch
  仍可能崩，按日志 `ICALL`/`NATIVE32_TRACE_EH` 补。
- **stdcall 弹参**：`RET(v,n)` 的 n 含 `this`；错一个就栈漂移，开 `MONTEZUMA_RET_CHECK=ON`。
- **跨架构**：`__rdtsc` 非 x86 退化为 `clock_gettime`；`crash_trace.c` 按 ABI 取信号上下文；
  Android 39 位 VA 用 `MONTEZUMA_DYNAMIC_MEM=ON`；arm64 大二进制加 `--stub-group-size=-1`。
- **Vulkan 性能**：不要把提交/等待放进每个 draw 的循环（一次提交/帧 + 单 render pass +
  arena + dynamic UBO descriptor 缓存 + 纹理/SPIR-V key 缓存是当前基线）。
- **Android**：`libmain.so` 入口名必须是 `SDL_main`；窗口必须存在（`SDL_VIDEODRIVER=android`
  也要开窗）；首次导入用 SAF 无需权限；CI 新 debug keystore 需先卸载旧版。
- **iOS**：iOS 26 SDK 必须 UIScene（SDL2 需打补丁 + plist `UIApplicationSceneManifest`）；
  图标必须走 `Assets.xcassets`（`CFBundleIconName`）；没有 Mac 时用巨魔装未签名 ipa；
  真机日志在 `Documents/montezuma.log`。
- **Linux 兼容基线**：Debian 10 已归档 → `archive.debian.org` + `Acquire::Check-Valid-Until false`；
  glibc 2.28 下记得 `-ldl`；CI 用 `readelf -V` 验证 GLIBC 符号版本上限。
- **CI**：`gen.tar.gz` 不入库，靠 WebDAV→cache；每个构建 job 恢复后会重跑幂等补丁；
  pre-release 由 tag 中的 `-` 判定。

## 8. 相关文档

`README.md`（总览与构建）、`docs/RECOMPILED_CODE.md`（生成树/补丁/校验）、
`docs/GAME_DATA.md`（游戏文件布局）、`docs/NOTES.md`（光标/音频/跨架构/诊断细节）、
`docs/BUILD-MOBILE.md`（Android/iOS 构建与侧载）、`docs/WHAT_IS_NOT_HERE.md`（合规边界）、
`tools/README.md`（各脚本用途）。
