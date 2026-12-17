# The Treasures of Montezuma — 静态重编译（原生 Linux，x86_64 / arm64）

把 2006 年 MSVC6 的 32 位 Windows 游戏 `TheTreasuresofMontezuma.exe` 编译成
**原生 64 位程序**：不用 Wine、不用模拟器、不加载 32 位运行时。Direct3D 8 换成
SDL2 渲染，BASS 1.x 换成 SDL2 混音，Win32 API 由 `vendor/win32hle` 在宿主上实现。

同一份源码在 **x86_64 和 arm64 的 Linux 上是同一条命令**，不需要工具链文件：

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

> **本仓库不含游戏文件，也不含重编译生成的 C 代码。**
> 克隆后不能直接编译：需要自备游戏（`docs/GAME_DATA.md`）和生成代码
> （`docs/RECOMPILED_CODE.md`）。`docs/WHAT_IS_NOT_HERE.md` 是完整清单。

## 状态

能稳定跑到教学棋盘：标题、名字输入、主菜单、多页开场剧情、棋盘、宝石交换、
悬停高亮、音效与音乐、游戏自带的 D3D8 金色箭头指针都正常，无崩溃。完整通关流程、
GPU 直绘后端、部分 D3D8 纹理阶段（stage1+）仍未实现/未验证，见「已知限制」。

## 你需要准备什么

仓库里没有游戏本身，也没有反编译出来的那棵树 —— 两者都从你这边来：

| 输入 | 放哪里 | 说明 |
|---|---|---|
| 游戏安装目录（EXE + `Data/` + `Music/` + `bass.dll`） | 任意位置，`-DMONTEZUMA_GAME_DIR=...` 指过去 | 你合法拥有的副本，仓库不提供 |
| pcrecomp 工具链 | clone 到仓库旁边即可，或 `--pcrecomp` 指过去 | `git clone https://github.com/sp00nznet/pcrecomp`（MIT） |
| Python 3 + `capstone` | `python3 -m pip install capstone` | pcrecomp 是 Python 工具，唯一的额外依赖 |

生成代码由这两样东西在你机器上现做，仓库只放 `MANIFEST.sha256`（412 个文件的指纹）。

## 构建

依赖（Debian/Ubuntu）：

```sh
sudo apt install cmake build-essential pkg-config libsdl2-dev libsdl2-ttf-dev
```

三步。第一步是把 EXE 翻译成 C（约 5 分钟），只在第一次或换 EXE 时做：

```sh
# 1. 反编译：EXE -> src/game/recomp/gen（lift + 切分 + 三处补丁 + 校验）
tools/recompile.sh --exe /path/to/game/TheTreasuresofMontezuma.exe

# 2. 编译（x86_64 与 arm64 同一条命令）
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMONTEZUMA_GAME_DIR=/path/to/game
cmake --build build -j4          # 内存 8 GB 以内建议 -j2；见下

# 3. 运行
./build/run-game.sh
```

`build_and_run.sh` 把 2、3 步包在一起并做依赖检查（它不跑第 1 步，
因为反编译要显式指定 EXE）：

```sh
bash build_and_run.sh --game-dir /path/to/game
```

- 生成代码按 `-O0` 编译（411 个翻译单元：410 个函数体文件 + 分发表，合计 340 MB 文本），
  十几分钟、峰值内存数 GB；项目自身代码按 `-DCMAKE_BUILD_TYPE` 优化。
- 产物约 200 MB，`build/montezuma`。
- **x86_64 与 arm64 用同一条命令**；只有在 x86 机器上给 arm64 交叉编译时才需要
  `-DCMAKE_TOOLCHAIN_FILE=toolchains/aarch64.cmake`（可选路径，见该目录的注释）。

`recompile.sh` 的细节（补丁做了什么、版本为什么必须锁）见
[docs/RECOMPILED_CODE.md](docs/RECOMPILED_CODE.md)。

## 运行

```sh
./build/run-game.sh                       # CMake 用 MONTEZUMA_GAME_DIR 生成的启动器
# 或
./build/montezuma /path/to/game/TheTreasuresofMontezuma.exe
```

EXE 所在目录会成为进程 cwd，并映射为 guest 的 `C:\`（游戏用 `Data\...` 相对路径
开文件）；`Data/`、`Music/`、`bass.dll` 必须和 EXE 在一起。

## 移动端（Android / iOS）

同一份重编译代码可以打包成 Android APK（arm64-v8a，SDLActivity + Vulkan，图标取自
游戏 EXE 的资源、固定横屏）和 iOS 应用包（arm64，MoltenVK，CI 打成可直接侧载的
无签名 `.ipa`），并已由 GitHub Actions 在 ubuntu / macOS runner 上实际编出。
**安装包不含任何游戏数据**（版权受限、体积大）：Android 首次启动弹出系统
文件夹选择器，用户选择包含 `TheTreasuresofMontezuma.exe` 的目录后复制到应用私有目录；
iOS 首次启动显示原生导入引导页，按提示通过“文件”App / Finder 文件共享把游戏放进
应用的 Documents 后点“重新检查”；Linux 包用 `./run-game.sh <游戏目录>` 启动。
iOS 的 `.ipa` 在**巨魔（TrollStore）**设备上直接用 TrollStore 打开即可安装
（TrollStore 会自行伪签名）。步骤、脚本与已知限制见
[docs/BUILD-MOBILE.md](docs/BUILD-MOBILE.md)：

```sh
bash tools/build_sdl_android.sh --ndk /opt/android/android-ndk-r27c -j2   # SDL 栈
bash tools/build_android.sh --native-only -j2                            # libmain.so
bash tools/build_android.sh -j2     # + Gradle APK（需 JDK 17 + Android SDK）
```

本地没有 JDK/Android SDK/Mac 时，交给 GitHub Actions：`.github/workflows/ci.yml`
在 ubuntu/macos runner 上分别构建桌面（含 lavapipe 离屏测试）、Android APK 和 iOS
应用包；生成代码树不入库，由 Actions 从 WebDAV 拉取并缓存在 Actions cache
（secrets `WEBDAV_URL` / `WEBDAV_USER` / `WEBDAV_PASS`）；推 `v*` tag 会把各平台产物
发到 GitHub Release。**发布约定**：在移植真正跑通之前不发正式版，所有 tag 都带
`-pre.N` 后缀（如 `v0.1.3-pre.1`、`v0.1.3-pre.2`），CI 自动把带后缀的 tag 标成
GitHub 的 pre-release。详见 `docs/BUILD-MOBILE.md` 的「GitHub Actions」一节。

### Linux 发布包的兼容性基线

CI 的 Linux 构建在 **Debian 10** 容器里完成（gcc 8.3 + glibc 2.28，apt 走
`archive.debian.org`）：项目是纯 C（C17 + 少量 GNU 扩展，没有 C++ 代码），gcc 8.3
可直接编译，无需 Rocky 8 的 gcc-toolset。产物有两个架构：

- `montezuma-linux-x86_64.tar.gz`（原生编译）
- `montezuma-linux-arm64.tar.gz`（`gcc-aarch64-linux-gnu` 交叉编译，arm64 的
  SDL2 2.0.9 / SDL2_ttf 2.0.15 取自 Debian 10 归档）

两个二进制所需 glibc 符号版本最高为 **2.27**（≤ 2.28），因此可在 Debian 10、
Ubuntu 18.10+、RHEL/Rocky 8+ 等任何 glibc ≥ 2.28 的发行版上运行。硬依赖只有
`libSDL2-2.0.so.0`、`libSDL2_ttf-2.0.so.0`、`libm/libdl/libpthread/libc`；
Vulkan loader（`libvulkan.so.1`）是运行时 `dlopen`，缺失时回退 CPU 光栅化。
复现脚本：`tools/build_linux_glibc228.sh`（在 `debian:10` 容器内运行，
`--arch x64|arm64`）。

## 目录结构

```
CMakeLists.txt            原生 x86_64/arm64 构建（无工具链文件）
build_and_run.sh          依赖检查 → 配置 → 构建 → 冒烟测试
NOTICE                    版权与第三方声明
docs/
  TOOLCHAIN.md            整条工具链与胶水层的使用说明（复用到同类游戏先看这篇）
  WHAT_IS_NOT_HERE.md     仓库边界：哪些东西要自备
  GAME_DATA.md            游戏文件放哪、检查什么
  RECOMPILED_CODE.md      生成代码的结构、校验、构建开关
  NOTES.md                D3D8 光标、音频后端、跨架构细节、诊断开关
  BUILD-MOBILE.md         Android / iOS 构建、打包、触控现状与已知限制
platform/
  android/                SDLActivity 壳（Gradle 工程、清单、图标）
  ios/                    Info.plist 模板（iOS 打包用）
cmake/PlatformSDL.cmake   Android/Apple 预构建 SDL2 栈导入
D3D8_VTABLE.md            D3D8 vtable 顺序与 GUID（兼容性参考）
src/
  main.c                  启动驱动：PE 加载 → shim 注册 → 进入 guest 入口
  montezuma_d3d8.c        D3D8 设备/纹理/顶点/设备光标
  montezuma_patch.c       手工 lift 的补丁函数（CRT 初始化等）
  montezuma_jmp.c         间接跳转落地
  crash_trace.c           SIGSEGV 回溯（x86-64 / aarch64 分 ABI）
  game/recomp/gen/        生成代码（不入库，只有 MANIFEST.sha256）
vendor/win32hle/          Win32 / D3D / BASS / 窗口 / 输入 / 音频的宿主实现
tools/
  recompile.sh            EXE → gen/：lift、切分、三处补丁、校验
  split_gen.py            按函数边界切分（gcc 不能吃原始大文件）
  patch_jmp.py            setjmp/longjmp 落地垫
  patch_eh.py             C++ 异常处理落地垫
  patch_dispatch.py       手工 lift 的函数接入分发表
  verify_gen.py           对照 MANIFEST.sha256 校验生成的树
  check_game_data.sh      检查游戏目录是否齐
toolchains/               可选的交叉编译工具链文件（非默认路径）
```

## 工作原理（三句话）

1. guest 是 **32 位语义**：x86 寄存器是 `uint32_t` 全局变量，所有访存是
   `va + RECOMP_MEM_BASE`（默认 16 TiB 处 mmap 4 GB），所以宿主必须是 64 位，
   但可以是任意 64 位架构。
2. Win32 调用不走模拟：`vendor/win32hle` 直接实现它们（窗口、GDI、文件、
   输入、音频、COM），未实现的导入在宽松模式下变成会自报名字的 stub。
3. D3D8 调用由 `src/montezuma_d3d8.c` 实现：几何在 CPU 上光栅化进 guest 后备缓冲，
   再由 SDL 呈现；设备光标用 `SDL_CreateColorCursor` 交还给窗口系统。

## 已知限制

- 生成代码必须由 pcrecomp 现做；用**不同版本**的 pcrecomp 生成的树没有验证过
  （`tools/verify_gen.py` 会逐文件告诉你差在哪里），见 `docs/RECOMPILED_CODE.md`。
- 完整通关未验证；剧情/关卡数据走通的部分见状态一节。
- 多纹理阶段（stage1+）未实现，仅 stage0 采样；少数特效可能因此缺失。
- `d3res_Release` 未释放像素副本（长时间运行的内存占用会缓慢增长）。
- 每帧一次 `GetProcAddress("DebugSetMute")` 失败会刷日志（无害）。
- 运行期只在 Linux（X11/Wayland 经 SDL）实测过；macOS 未验证。移动端由
  GitHub Actions 编出 debug APK 与无签名 iOS `.ipa`（见 `docs/BUILD-MOBILE.md`）。
- C++ 异常（MSVC EH）：只有 `sub_004A4A80`（`Quest.sav` 读取）的 catch funclet 有
  手写 lift 与宿主落地垫；存档/文件缺失时游戏抛 `catch(int)` 已被正常接住。其余
  约 9 个 catch funclet 尚未注册进分发表（见 `src/montezuma_patch.c` 的说明），
  在对应函数抛异常时仍可能崩溃。

## 诊断开关（排查问题先看这里）

| 变量 | 作用 |
|---|---|
| `HLE_D3D8TRACE=1` | 每个 D3D8 方法名与参数 |
| `HLE_FILETRACE=1` | guest 每次开文件，以及它被解析到哪里 |
| `HLE_CURSORTRACE=1` | `LoadCursorA` / `SetCursor` / `ShowCursor` 与设备光标设置 |
| `HLE_MSGTRACE=1` | 窗口消息 |
| `BASS_TRACE=1` / `BASS_DUMP=out.wav` | 音频加载/播放；把混音输出写成 wav（无声卡机器可用） |
| `MONTEZUMA_DUMP=frames.ppm` | 把第 N 帧写成 PPM，机器上无显示器时验证"画了什么" |
| `MONTEZUMA_PERF=1` | 每 120 帧输出分阶段耗时（提升代码 / 渲染后端 / CPU 光栅 / 呈现）、每帧三角形数与 GPU 提交次数；`MONTEZUMA_PERF_EVERY=N` 调周期 |
| `MONTEZUMA_VK_STATS=1` | 每 120 帧输出 Vulkan 后端计数：GPU/CPU 回退、shader 状态缓存命中、纹理转换命中与实际转换次数 |
| `HLE_BOOT_PERMISSIVE=1` | 未实现导入变自报名字 stub（默认开） |
| `HLE_KEEPALIVE=1` | 窗口关闭不退出（远程会话断开后还能回来） |

Android 上所有 `stdout`/`stderr` 输出（包括崩溃回溯）会自动转发到 logcat，用
`adb logcat -s montezuma` 就能看到；上面的环境变量在 Android 上需要在启动前设置
（普通 release 安装无法设置，默认已开启 Vulkan 后端）。

细节（设备光标的对应实现、BASS→SDL 混音、跨架构注意点）在 `docs/NOTES.md`。

## 声明

见 `NOTICE`：本仓库不含游戏本体与其衍生代码，未授予再分发许可。游戏文件由使用者
自行提供；反编译代码由使用者用上游 [pcrecomp](https://github.com/sp00nznet/pcrecomp)
（MIT）从自己的 EXE 生成，双方各自自负合规责任。
