# 本仓库包含什么、不包含什么

## 包含（源码）

- `src/` —— 游戏侧的 HLE 适配层：D3D8 设备/纹理/顶点、BASS 音频、启动驱动、
  崩塌回溯、手工 lift 的补丁函数。
- `vendor/win32hle/` —— Win32/DirectX/BASS 的宿主实现（窗口、GDI、输入、
  文件路径映射、PE 导入、COM 辅助、音频混音）。
- `CMakeLists.txt`、`build_and_run.sh`、`toolchains/` —— 构建。
- `tools/` —— 从 EXE 生成 C 代码的完整工具链（`recompile.sh` + 切分 + 三处补丁
  + 校验），以及游戏目录检查。
- `docs/`、`D3D8_VTABLE.md`、`NOTICE` —— 说明与声明。
- `src/game/recomp/gen/MANIFEST.sha256` —— 生成代码的文件清单与校验和（**只有清单**）。

## 不包含（需要你自己提供）

1. **游戏本身的任何文件**：`TheTreasuresofMontezuma.exe`、`Data/`（贴图、关卡、
   字体、配置）、`Music/`、`bass.dll`。这些是 Alawar / 发行商的有版权作品，
   **不在本仓库、也不在本仓库的历史里**。见 `docs/GAME_DATA.md`。
2. **重编译生成的 C 代码**（`src/game/recomp/gen/` 下的 410 个 `.c`）。它是游戏
   可执行文件的机械翻译，同样不是自由作品。**由 `tools/recompile.sh` 在你机器上
   从你的 EXE 现做**，本仓库只发布它的清单与校验和。
3. **反编译器本体**。它是独立的上游项目，不在本仓库里：

   ```sh
   git clone https://github.com/sp00nznet/pcrecomp    # MIT
   ```

   `recompile.sh` 会自动在仓库同级找 `pcrecomp` / `pcrecomp-main`，也可以用
   `--pcrecomp` 或 `PCRECOMP` 指定。

`.gitignore` 把前两类路径整体排除，所以本地放好之后 `git status` 也是干净的。

## 用法上的含义

- `git clone` 之后**不能直接编译**，但**三条命令就能编译**：

  ```sh
  tools/recompile.sh --exe /path/to/game/TheTreasuresofMontezuma.exe
  cmake -B build -DCMAKE_BUILD_TYPE=Release -DMONTEZUMA_GAME_DIR=/path/to/game
  cmake --build build -j4
  ```

- 生成代码缺失时 CMake 会在 configure 阶段停下，打印的正是上面第一条命令，
  不会出现莫名其妙的链接错误。
- 本项目**不**重造反编译器：lift 用的是上游 pcrecomp，本项目只负责
  "lift 之后的这一层"（切分、三处 guest 语义补丁、HLE 运行时）。补丁按 guest VA
  定位，因此版本必须配套 —— `MANIFEST.sha256` 与 `recompile.sh` 里的 EXE
  SHA-256 就是这个配套关系的两端。
