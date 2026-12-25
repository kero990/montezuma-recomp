# The Treasures of Montezuma 原生重编译版

让 2006 年的 Windows 经典三消游戏 **《蒙特祖玛的宝藏》（The Treasures of Montezuma）** 直接运行在 Linux、Android 和 iOS 上，无需 Wine 或模拟器。

## 关于游戏

由 Visual Shape Games 开发、Alawar Entertainment 于 2006 年发行的阿兹特克主题限时三消：跟随考古学家 Emily Jones 博士在 1935 年的墨西哥寻找失落的阿兹特克古城，通过交换宝石完成限时目标，激活 7 种力量图腾，共 41 关、5 个章节，另有 4 个小游戏与 8 个奖励关卡。

本项目**不含任何游戏文件**，请使用自己合法拥有的 Windows 版原版游戏。

- **购买渠道**：[Big Fish Games（正版，含试玩）](https://www.bigfishgames.com/games/1346/treasures-of-montezu/)
- **所需文件指纹**（`TheTreasuresofMontezuma.exe`，1,986,560 字节）：
  - SHA-256：`99c4a6eab6eb67abf46cdfead8a4b23a83c2c58ab8db25b3f6b08d9cd7a0160f`
  - SHA-1：`8b62c6149a20b315d1123edae29a48bca45076da`
  - MD5：`5a74cc6be5764fa3f2c26c4b46d9c5e8`

**工具链**：使用 [pcrecomp](https://github.com/sp00nznet/pcrecomp) 将原版 32 位 Windows 程序静态重编译为原生 C 程序，再用 SDL2 与 Vulkan 提供画面、输入和声音。

## 下载与使用

从 [Releases](https://github.com/kero990/montezuma-recomp/releases/latest) 下载对应平台的安装包：

| 文件 | 平台 |
|---|---|
| `montezuma-linux-x86_64.tar.gz` | Linux x86_64 |
| `montezuma-linux-arm64.tar.gz` | Linux arm64（如飞腾、树莓派等） |
| `Montezuma-android-arm64-debug.apk` | Android arm64 |
| `Montezuma-ios-unsigned.ipa` | iOS arm64（需侧载） |

所有安装包都**不含游戏数据**，需要你自己导入一份原版游戏目录：

```
<游戏目录>/
  TheTreasuresofMontezuma.exe
  bass.dll
  Data/
  Music/          ← 6 首 .ogg，原安装包中常与 Data/ 分开，别漏掉
```

### Linux

解压后运行，把游戏目录作为参数传进去：

```sh
tar -xzf montezuma-linux-x86_64.tar.gz
cd montezuma-linux-x86_64
./run-game.sh /path/to/game
```

SDL2 等运行库已随包附带，无需额外安装；支持 Vulkan 的机器会自动启用 Vulkan 渲染，没有则回退到软件渲染。

### Android

安装 APK 后首次启动会弹出文件夹选择器，选中上面的游戏目录即可（应用会自动复制到私有目录）。也可以提前把游戏文件放到 `Android/data/org.montezuma.recomp/files/game/`，或用 `adb push` 推进该目录，启动时会自动识别。

### iOS

下载 `Montezuma-ios-unsigned.ipa`，用 TrollStore、AltStore 或 Sideloadly 安装（TrollStore 可直接打开未签名 ipa 自动伪签名）。首次启动会显示导入引导：用「文件」App 或 Finder 文件共享，把游戏目录放进本应用的 `Documents`（`Documents/` 或 `Documents/game/` 均可），然后回应用点「重新检查」。

> 卸载应用前请备份游戏目录中的存档（`Players/Player/` 与 `Options.ini`）。

## 自行编译

需要一件自备输入：与上面指纹一致的原版 `TheTreasuresofMontezuma.exe`；以及 pcrecomp（[获取方式](https://github.com/sp00nznet/pcrecomp)）与 Python 3 + `capstone`。先从自己的游戏生成代码，再编译：

```sh
git clone https://github.com/sp00nznet/pcrecomp
python3 -m pip install capstone
tools/recompile.sh --exe /path/to/game/TheTreasuresofMontezuma.exe
```

之后按平台构建：

**Linux x86_64 / arm64**（两架构同一条命令）：

```sh
sudo apt install cmake build-essential pkg-config libsdl2-dev libsdl2-ttf-dev
cmake -B build -DCMAKE_BUILD_TYPE=Release -DMONTEZUMA_GAME_DIR=/path/to/game
cmake --build build -j4
./build/run-game.sh
```

**Android**（需 NDK r27c；打 APK 还需 JDK 17 + Android SDK）：

```sh
bash tools/build_sdl_android.sh --ndk /opt/android/android-ndk-r27c -j2
bash tools/build_android.sh -j2
```

**iOS**（需 Mac + Xcode + MoltenVK 1.4.2，产出无签名 `.app` / `.ipa`）：

```sh
bash tools/build_sdl_ios.sh --prefix "$PWD/build/ios-deps/prefix" -j2
```

移动端更详细的依赖与打包步骤见 [docs/BUILD-MOBILE.md](docs/BUILD-MOBILE.md)。

---

版权与第三方声明见 [NOTICE](NOTICE)。游戏本体归原权利方所有，本项目不提供也不授权分发游戏文件。
