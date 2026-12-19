# 移动端移植（Android / iOS）

同一个静态重编译出来的游戏，桌面路径是 `build/montezuma <EXE>`；移动端把同一份
`MAIN_SOURCES + HLE_SOURCES + GEN_SOURCES` 编译成平台要求的入口形态，SDL2 负责
窗口、输入、音频，Vulkan（Android 的 libvulkan / iOS 的 MoltenVK）负责渲染。

## 当前状态

| 平台 | 状态 | 说明 |
|---|---|---|
| Android arm64-v8a | **已跑通**：本机（WSL1 + NDK r27c）与 GitHub Actions 都编译链接出 `libmain.so`；Actions 上 Gradle 打出 debug APK（artifact `apk-debug`） | APK **不含游戏数据**：首次启动弹出系统文件夹选择器，用户导入后复制到应用私有目录（`GameImporter.java`）；Gradle 只打包（不调 NDK/CMake）；启动图标继承游戏 EXE 图标（`mipmap-*` + v26 自适应图标），强制横屏（`SDL_HINT_ORIENTATIONS` + manifest `sensorLandscape`） |
| iOS arm64 | **可编译打包，真机待复测**：GitHub Actions `macos-latest`（Xcode 26.6）编出无签名 `montezuma.app` 并打成 `Montezuma-ios-unsigned.ipa`（artifact `ios-app-unsigned`） | 应用包**不含游戏数据**：首次启动显示原生导入引导页（步骤说明 + “打开文件 App” + “重新检查”），用户通过“文件”App / Finder 文件共享把游戏放进 Documents 后点“重新检查”；`.ipa` 可用巨魔（TrollStore）直接安装（自动伪签名），见下文；已接入 iOS 13+ UIScene 生命周期（iOS 26 SDK 强制要求，`tools/patch_sdl2_ios.py` 给 SDL2 打补丁）、图标用 `Assets.xcassets`，日志写到 `Documents/montezuma.log`；需要 Mac + Xcode + iOS 版 SDL2 静态库 + MoltenVK 才能自行构建 |
| Linux 桌面 | 既有路径不变；Release 改为 Debian 10（gcc 8.3 / glibc 2.28）构建 x86_64 + arm64 双架构 | Android/iOS 的改动全部在 `#if ANDROID/APPLE/MZ_IOS` 或 `mz_platform.c` 末尾；CI 里用 lavapipe 跑 `test_vk_offscreen`；两架构二进制所需 glibc 符号版本 ≤ 2.27 |

## 代码层面已经做了的适配

- **入口**
  - Android：`CMakeLists.txt` 在 `ANDROID` 下把目标改为 `SHARED` 库、`OUTPUT_NAME main`；
    `libSDL2.so` 的 `SDLActivity` 加载 `libmain.so` 并 `dlsym("SDL_main")`。
    `src/main.c` 在 `__ANDROID__ || MZ_IOS` 下包含 `<SDL2/SDL_main.h>`，把 `main` 改名为 `SDL_main`。
  - iOS：`add_executable(... MACOSX_BUNDLE)`，SDL 的 UIKit `main` 调用 `SDL_main`。
- **guest 地址空间**：Android arm64 内核常是 39 位用户 VA（512 GiB），16 TiB 的
  `RECOMP_MEM_BASE` 映射不了；iOS 设备也会拒绝固定 16 TiB 槽位（启动即报
  `cannot reserve the guest's 4 GB at 0x100000000000 (RECOMP_MEM_BASE): the range is in use`）。
  `CMakeLists.txt` 在 `ANDROID` 或 `IOS` 下默认
  `MONTEZUMA_DYNAMIC_MEM=ON`（g_mem_base 运行期挑选，语义相同，只是每次 guest 访问多一次加载）。
- **渲染**：`ANDROID` 下默认 `MONTEZUMA_VK=ON`；`main.c` 在移动端默认设
  `MONTEZUMA_RENDER_BACKEND=vk`，没有 Vulkan 设备时照旧回退 CPU 软光栅。
  `mz_vk.c` 增加了 `VK_KHR_android_surface` / `VK_EXT_metal_surface` 扩展候选；
  iOS 没有 loader 可 `dlopen`，用 `MONTEZUMA_VK_LINKED=ON` + `MONTEZUMA_VK_LIB=libMoltenVK.a`，
  `vkGetInstanceProcAddr` 直接取自静态库（iOS 下 CMake 强制打开 LINKED）。
- **资源/路径：用户导入模式**（`src/mz_platform.c`，在打开任何窗口之前调用）
  移动端安装包**不内置任何游戏数据**（版权受限、体积大），首次运行由用户导入一次：
  - 桌面：`argv[1]` 原样返回。
  - Android：依次检查 `SDL_AndroidGetExternalStoragePath()/game/`（即
    `Android/data/org.montezuma.recomp/files/game/`，可用 `adb push` 手动放入）与
    `SDL_AndroidGetInternalStoragePath()/game/`，都没有时通过 JNI 调
    `SDLActivity.requestGameImport()`：弹说明对话框 → 系统目录选择器
    （`ACTION_OPEN_DOCUMENT_TREE`）→ `GameImporter.java` 在后台线程递归拷贝到
    `<external files>/game/`（先写 `game.import` 再改名，带 Toast 提示）。
    native 侧轮询 `GameImporter.getState()` 等待完成；取消则退出。EXE 允许在
    `game/` 或 `game/<子目录>/`（用户选到上一级文件夹的情况）。
  - iOS：检查 `$HOME/Documents/`、`Documents/game/` 及一层子目录（用户把游戏文件
    放进“文件”App 里本应用的 Documents 即可，原地读写，存档也写在那里）；
    找不到时显示原生 UIKit 导入引导页（`platform/ios/mz_ios_ui.m`）：说明两种拷贝
    方法，提供“打开‘文件’App”“重新检查”“退出”按钮；用户拷贝完成后点“重新检查”
    立即重新扫描，无需重启。注意 SDL2 的 `SDL_GetPrefPath()` 在 iOS 返回的是
    `Library/Application Support/...`（Files App 不可见），所以这里直接用
    `HOME/Documents`。stderr 重定向到 `Documents/montezuma.log`，真机无 Xcode 也能看
    启动日志。
  - iOS 生命周期：Info.plist 声明 `UIApplicationSceneManifest`（scene delegate 为
    `SDLUIKitSceneDelegate`）。`tools/build_sdl_ios.sh` 在编译 SDL2 2.30.11 前用
    `tools/patch_sdl2_ios.py` 给 SDL2 打补丁：新增 `SDLUIKitSceneDelegate`
    （`scene:willConnectToSession:options:` 里启动 `SDL_main`）、
    `SDL_UIKitGetWindowScene()`，窗口/消息框改用 `initWithWindowScene:` 挂到当前
    scene。这是 Xcode 26 / iOS 26 SDK 的硬性要求（Apple TN3187：未迁到 UIScene 的
    应用会在启动时被系统终止，表现为“不加载资源直接闪退”）；旧版无 scene 清单的
    Info.plist 仍走旧路径。
  - 两者都保留 `assets/game` / `<bundle>/game` 的打包回退（供开发者自测），
    但 CI 与正式产物不会打包它。
  - 移动端 `argc < 2` 不再报 usage。
- **崩溃栈**：Android 无 `execinfo.h`，`crash_trace.c` 在 `__ANDROID__` 下输出占位信息。
- **SDL 栈**（`cmake/PlatformSDL.cmake`）：`ANDROID OR APPLE` 时从 `MONTEZUMA_SDL2_DIR`
  导入 `SDL2::SDL2`、`SDL2_ttf::SDL2_ttf`（附带 `Freetype::Freetype`）；iOS 另外附带
  `libSDL2main.a`。Android 额外链接 `android log`。

## Android 构建

### 依赖

| 组件 | 说明 |
|---|---|
| NDK | r27c（clang 18.0.3），`ANDROID_NDK_HOME` 或 `--ndk` |
| CMake | ≥ 3.20 |
| SDL 前缀 | `tools/build_sdl_android.sh` 一键构建 SDL2 2.30.11 + freetype 2.13.3 + SDL2_ttf 2.22.0（arm64-v8a，API 24） |
| 游戏文件 | **构建 APK 不需要**（不打包）；真机首次启动时由用户导入（同桌面布局：`TheTreasuresofMontezuma.exe`、`Data/`、`Music/`、`bass.dll`） |
| APK 打包（可选） | JDK 17 + Android SDK（`platforms;android-34`、`build-tools;34.0.0`） |

### 一键流程

```sh
# 1. SDL 栈 -> build/android-deps/prefix（默认经 ghfast.top 镜像下载源码）
bash tools/build_sdl_android.sh --ndk /opt/android/android-ndk-r27c -j2

# 2. 只编 native 库（不需要 SDK/JDK，WSL 里可跑；产物 build/android-game/libmain.so）
bash tools/build_android.sh --native-only -j2

# 3. 完整 APK（需要 JDK 17 + ANDROID_HOME）
bash tools/build_android.sh --sdl-dir build/android-deps/prefix -j2
#  -> platform/android/app/build/outputs/apk/debug/app-debug.apk
#  adb install -r <apk>；日志 adb logcat -s SDL montezuma DEBUG
```

`build_android.sh` 做三件事：

1. `cmake -DCMAKE_TOOLCHAIN_FILE=<ndk>/build/cmake/android.toolchain.cmake
   -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DMONTEZUMA_SDL2_DIR=...`
   构建 `libmain.so`；
2. 把 `libmain.so`、`libSDL2.so`、`libSDL2_ttf.so` 拷进
   `platform/android/app/src/main/jniLibs/arm64-v8a/`（并清掉旧脚本可能留下的
   `src/main/assets/game/`）；**不拷贝任何游戏数据**；
3. 写 `platform/android/local.properties`（只有 `sdk.dir`，不入库），然后
   `bash ./gradlew --no-daemon assembleDebug`。Gradle **不调用 NDK/CMake**：`app/build.gradle`
   把步骤 2 暂存好的 `libmain.so`、`libSDL2*.so` 原样打进 APK，
   所以 AGP 版本与 NDK 版本互相独立。

### APK 里的启动链路

```
SDLActivity (Java, org.libsdl.app)
  -> System.loadLibrary("SDL2")    libSDL2.so
  -> System.loadLibrary("main")    libmain.so
  -> dlsym("SDL_main")             main.c 的 main()
  -> mz_platform_game_exe()        检查 <external>/game；没有则弹导入对话框 +
                                   目录选择器 -> GameImporter 拷到
                                   Android/data/org.montezuma.recomp/files/game/
  -> recomp_host_boot(exe)         与桌面同一套 HLE + Vulkan
```

`AndroidManifest.xml`：`sensorLandscape`、`appCategory="game"`、`resizeableActivity="false"`、
全屏无标题栏主题、API 24+、无任何权限；`android:hardwareAccelerated="true"` 下 Vulkan 表面由
`SDL_Vulkan_CreateSurface` 创建。**强制横屏**由三层保证：Manifest 的 `sensorLandscape`、
`screen.c` 的 `SDL_HINT_ORIENTATIONS`，以及 `SDLActivity.enforceGameOrientation()` 在 UI 线程
请求 `SCREEN_ORIENTATION_SENSOR_LANDSCAPE`（`onCreate`/`onResume`/`onConfigurationChanged`，
1 秒限频，兜底 Android 16+ 大屏忽略方向与 OEM 竖屏兼容模式）。即使系统最终仍给竖屏，
画面也会按 1024×768 **等比居中 letterbox**（黑边），不会拉伸变形。
触摸映射：`to_game()` 用表面像素尺寸（swapchain extent）+ 图片矩形换算，letterbox/竖屏下
点击位置与画面一致。Vulkan swapchain 不做预旋转：`preTransform=IDENTITY`、extent 取
`currentExtent`，画面按当前方向绘制由合成器旋转（横屏 + 竖屏原生面板时 `currentTransform`
为 ROTATE_90/270，不能照抄成 `preTransform`，否则画面会横倒并被压成细条）。

### WSL1 上踩过的坑（脚本/文档已规避）

- **NDK r27c 的 clang-18 在 WSL1 上 `Exec format error`**：PIE 可执行文件最后一个
  `PT_LOAD` 段 `p_align=0x200000`，WSL1 的 4.4 内核拒绝加载。改 ELF 头该段 align 为
  `0x1000` 即可（只改 `toolchains/llvm/prebuilt/linux-x86_64/bin/clang-18` 自身，
  `clang-19` 以外其他组件不受影响）。脚本检测到 `clang` 跑不起来时会在报错里提示。
- **wslfs 上 `tar -xzf` 解压带符号链接的源码包报 `Function not implemented`**：
  `build_sdl_android.sh` 用 Python `tarfile` 解压。

### 触控与输入现状

- **单指点击/拖动**：SDL2 默认把触摸合成为鼠标事件（`SDL_HINT_TOUCH_MOUSE_EVENTS`
  默认开，合成事件的 `which == SDL_TOUCH_MOUSEID`），而 `hle_screen_pump()`
  （`vendor/win32hle/screen.c`）对 `SDL_MOUSEMOTION` / `SDL_MOUSEBUTTONDOWN/UP`
  不区分来源，经 `to_game()` 映射后就是 guest 的 `WM_MOUSEMOVE` / `WM_LBUTTONDOWN/UP`。
  `to_game()` 按 **swapchain 表面像素尺寸 + 图片矩形** 映射（Vulkan 等比 letterbox 后由
  `mz_vk_present_picture()` 回传），已在 Xvfb 竖屏 600×900、宽屏 1000×450、4:3 800×600 下
  验证点击命中；尚待真机验证触控手感。
- **待做/待验证**：
  - 真机验证触控手感与 `confine_update()` 的鼠标抓取（`SDL_SetRelativeMouseMode`）
    在 Android/iOS 上是否干扰点击回传；
  - 多点触控/手势（右键 = 双指或长按）目前没有单独处理；
  - 软键盘/文本输入（角色名等）未接 `SDL_StartTextInput`。
- **其他已知限制**：APK 签名/图标仍是 SDL 模板默认的 `ic_launcher.png`，发布需自备
  keystore；首次导入是 Java 侧后台线程拷贝，只有开始/完成/失败 Toast，没有百分比进度条
  （几百 MB 数据在低端机可能几秒到几十秒）；导入期间不要退出应用。
- **导入入口**：`GameImporter.java` 使用系统 `ACTION_OPEN_DOCUMENT_TREE`，无需任何
  存储权限；用户也可以把游戏文件直接放到 `Android/data/org.montezuma.recomp/files/game/`
  （`adb push` 或 Android 10 及以下的文件管理器），启动时会直接识别、不再弹选择器。

## GitHub Actions（公开仓库 + 公开 Release）

仓库公开，但**不含任何游戏文件**（`assets/` 与 `src/game/recomp/gen/` 被 `.gitignore`
排除）。`.github/workflows/ci.yml` 在 GitHub 托管 runner 上跑；CI 只需要生成代码树，
各平台产物都不含游戏数据：

| job | runner | 做什么 |
|---|---|---|
| `deps` | ubuntu-latest | 从 WebDAV 拉取 `gen.tar.gz` 并存入 Actions cache（命中则跳过） |
| `linux` | ubuntu-latest + `debian:10` 容器 | 矩阵 `x64` / `arm64`：恢复 cache；`tools/build_linux_glibc228.sh` 在 Debian 10（gcc 8.3、glibc 2.28）里构建，x64 原生、arm64 用 `gcc-aarch64-linux-gnu` 交叉（arm64 SDL2 2.0.9 / SDL2_ttf 2.0.15 取自 Debian 10 归档）；`-DMONTEZUMA_VK=ON`；x64 另在宿主 lavapipe 上跑 `test_vk_offscreen`；打包 `montezuma-linux-x86_64.tar.gz` / `montezuma-linux-arm64.tar.gz`（`montezuma` + `run-game.sh`，不含游戏数据），并校验二进制所需 glibc 符号版本 ≤ 2.28（实测最高 GLIBC_2.27） |
| `android` | ubuntu-latest | 恢复 cache；JDK 17 / SDK 34 / NDK r27c，编 `libmain.so` + `assembleDebug` APK（不含游戏数据） |
| `ios` | macos-latest | 恢复 cache；`build_sdl_ios.sh` 编静态 SDL，MoltenVK 1.4.2 静态库，Xcode 无签名编 `montezuma.app`（不含游戏数据） |
| `release` | ubuntu-latest | 仅 `v*` tag：汇总四平台产物，发 GitHub Release（APK / iOS ipa / Linux x86_64 + arm64 tar.gz / `SHA256SUMS.txt`）；tag 带 `-pre.N` 后缀时自动标为 pre-release |

### 不入库的输入：WebDAV + Actions cache

在本仓库 Settings → Secrets and variables → Actions 配好（与其它移植仓库同名）：

| secret | 含义 |
|---|---|
| `WEBDAV_URL` | 存放 `gen.tar.gz` 的 WebDAV 目录，如 `https://host/dav/montezuma` |
| `WEBDAV_USER` / `WEBDAV_PASS` | HTTP Basic 认证，可留空 |

在生成过代码的机器上（仓库根目录）打包并上传到该目录：

```sh
tar -czf gen.tar.gz -C . src/game/recomp/gen
```

压缩包内路径相对仓库根（`src/game/recomp/gen/...`），`tools/ci_deps.sh` 下载后
直接解到仓库根。`game.tar.gz` 已不再需要（CI 不打包游戏数据，可留在 WebDAV 不管）。
`deps` job 只在 cache 未命中时访问 WebDAV，成功后以
`mz-deps-<MANIFEST.sha256 哈希>` 存入 Actions cache；`linux`/`android`/`ios` 只恢复
cache（`fail-on-cache-miss: true`），所以 secrets 只在冷缓存时需要。本地已有文件时
脚本直接跳过（`--check` 输出 `ready=true`）。

### 触发与发布

- push `main`/`master`、`workflow_dispatch`：跑 `deps` + 构建 job（linux 矩阵两个 +
  android + ios），不发布。
- push `v*` tag：额外跑 `release` job，把 `Montezuma-android-arm64-debug.apk`、
  `Montezuma-ios-unsigned.ipa`、`montezuma-linux-x86_64.tar.gz`、
  `montezuma-linux-arm64.tar.gz`、`SHA256SUMS.txt` 发成 GitHub Release（`GITHUB_TOKEN`，需仓库 Actions 允许 workflow 写：Settings →
  Actions → General → Workflow permissions → Read and write）。
- **版本号约定**：未真正跑通前不发正式版，tag 一律用 `vX.Y.Z-pre.N`（例如
  `v0.1.3-pre.1`）；`release` job 用 `contains(github.ref_name, '-')` 自动设为
  pre-release。APK 的 `versionName` 取自 tag（`MONTEZUMA_VERSION`），
  `versionCode` 取 git 提交数（单调递增）；iOS 的 `CFBundleShortVersionString`
  来自 `-DMONTEZUMA_VERSION=...`；启动日志第一行打印 `[montezuma] version ...`。
- CI 在恢复/下载生成树后会再跑一遍 `tools/patch_eh.py` 与
  `tools/patch_dispatch.py`，所以 WebDAV 上的旧 `gen.tar.gz` 也能得到最新的落地垫
  与手写 lift（这两个脚本幂等）。
- 国内下载 Release 资产可走镜像：
  `https://ghfast.top/https://github.com/kero990/montezuma-recomp/releases/download/<tag>/<file>`
- 各平台产物都**不含游戏数据**：Android 首次启动导入、iOS 放进 Documents、Linux
  `./run-game.sh <游戏目录>`；用户需自备合法持有的原版游戏文件。

## iOS 构建（需 Mac，Actions 上已跑通）

```sh
# 1. 在 macOS 上编 iOS 静态 SDL 栈 -> build/ios-deps/prefix
bash tools/build_sdl_ios.sh --prefix "$PWD/build/ios-deps/prefix" -j2

# 2. 取 MoltenVK 1.4.2 的 iOS 包（34 MB）：
#    https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-ios.tar
#    解压后：MoltenVK/MoltenVK/include/vulkan/vulkan.h
#            MoltenVK/MoltenVK/static/MoltenVK.xcframework/ios-arm64/libMoltenVK.a
tar -xf MoltenVK-ios.tar

# 3. 配置并构建（无签名）
cmake -S . -B build-ios -G Xcode \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DMONTEZUMA_SDL2_DIR="$PWD/build/ios-deps/prefix" \
  -DMONTEZUMA_VK=ON \
  -DMZ_VK_INCLUDE="$PWD/MoltenVK/MoltenVK/include" \
  -DMONTEZUMA_VK_LIB="$PWD/MoltenVK/MoltenVK/static/MoltenVK.xcframework/ios-arm64/libMoltenVK.a"
cmake --build build-ios --config Release -- \
  -sdk iphoneos -destination 'generic/platform=iOS' \
  CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO
#  产物 build-ios/Release-iphoneos/montezuma.app（不含游戏数据）
#  安装并签名后，把游戏文件（TheTreasuresofMontezuma.exe、Data/、Music/、bass.dll）
#  通过“文件”App 或 Finder/iTunes 文件共享放进本应用的 Documents（或 Documents/game/）
#  （Info.plist 已开 UIFileSharingEnabled + LSSupportsOpeningDocumentsInPlace）

# 4. 打成侧载用的 .ipa（TrollStore / AltStore / Sideloadly 均可识别）
rm -rf Payload && mkdir -p Payload
cp -R build-ios/Release-iphoneos/montezuma.app Payload/
zip -qry Montezuma-ios-unsigned.ipa Payload
```

### 用巨魔（TrollStore）侧载（无需 Mac / 签名）

1. 下载 Release 里的 `Montezuma-ios-unsigned.ipa`，传到设备（AirDrop、iCloud 云盘/“文件”
   App、或局域网 HTTP 都行）。
2. 在“文件”或分享菜单里选择用 **TrollStore** 打开该 ipa → Install。TrollStore 会
   在设备上用 ldid 做伪签名，未签名 ipa 可直接安装；无需开发者证书。
3. 首次启动后会显示“需要导入游戏文件”引导页：按页面说明用“文件”App（或电脑上的
   Finder / iTunes 文件共享）把游戏目录放到本应用的 `Documents`（`Documents/`、
   `Documents/game/` 或 `Documents/<任意一层>/`，里面必须有
   `TheTreasuresofMontezuma.exe` + `Data/` + `Music/` + `bass.dll`），然后回到应用点
   “重新检查”即可，无需重启；也可点“打开‘文件’App”直接跳转。启动日志在
   `Documents/montezuma.log`。
4. 若 TrollStore 提示签名/权限问题：确认设备已开启开发者模式、且 TrollStore 版本
   支持当前 iOS；本 app 没有特殊 entitlements 需求，普通 app 权限即可运行。

iOS 图标来自游戏 EXE 的图标资源，放在 `platform/ios/Assets.xcassets/AppIcon.appiconset`
（iPhone/iPad 全套尺寸 + 1024 营销图标），由 CMake 交给 Xcode 的 `actool` 编成
`Assets.car`，`Info.plist` 用 `CFBundleIconName=AppIcon` 引用；Android 图标同样来自
EXE 资源（`mipmap-*/ic_launcher.png` + `mipmap-anydpi-v26` 自适应图标）。

- `CMakeLists.txt` 在 `IOS` 下设 `MACOSX_BUNDLE`、`platform/ios/Info.plist.in`、`MZ_IOS=1`、
  `enable_language(OBJC)`，编入 `platform/ios/mz_ios_ui.m`（ARC，导入引导 + 日志），
  把 `Assets.xcassets` 以 `ASSETCATALOG_COMPILER_APPICON_NAME=AppIcon` 加入 target，
  强制 `MONTEZUMA_VK_LINKED=ON`，并链接 `UIKit/Foundation/Metal/OpenGLES/...` 框架。
- `PlatformSDL.cmake` 在 `IOS` 下只找 `.a`，并把 `libSDL2main.a` 挂到 `SDL2::SDL2` 上。
- `mz_vk.c` 的 `MZ_VK_LINKED` 分支用 `&vkGetInstanceProcAddr`，实例扩展包含
  `VK_EXT_metal_surface`；`SDL_Vulkan_CreateSurface` 在 iOS 上即 WS/UIView 表面。
- 编译/打包已由 CI 验证（Xcode 26.6 / iOS SDK 26.5 / MoltenVK 1.4.2 静态库）。
  真机运行待复测：MoltenVK 运行期与 `mz_vk_backend.c` 的着色器/管线特性要求、UIScene
  生命周期下 SDL2 的启动/旋转、导入引导页，以及 Xcode 签名（团队/描述文件）。
