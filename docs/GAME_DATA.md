# 自备游戏文件（GAME_DATA）

本仓库不分发游戏的任何文件。要运行，你需要自己合法拥有的一份
*The Treasures of Montezuma*（Alawar，2006，Windows 版）。

## 需要的目录结构

游戏是以"安装目录即工作目录"的方式运行的：EXE 所在目录会成为进程 cwd，
guest 的 `C:\` 也映射到这里（游戏用 `Data\...` 这类相对路径开文件）。
所以把安装目录原样放在一起即可：

```
<game dir>/
  TheTreasuresofMontezuma.exe     必需：PE 映像（.data/.rsrc 都在里面）
  bass.dll                        必需：音频库文件（本体由本项目替代，但游戏会查它）
  Data/
    Config/Options.ini            必需：分辨率、Cursor=graphical 等
    Gfx/ ...                      必需：贴图、字体图集、Cursor.tga
    Sfx/ ...                      必需：音效 wav
    Lvl/ Txt/ Forms/ ...          必需：关卡、文本、界面
  Music/                          必需：6 首 .ogg；原始安装包里是单独目录，容易漏
  Objects.log                     可选
```

最省事的做法：把整个安装目录复制过来，删掉不需要的 readme/安装器即可。

## 放在哪里

按优先级：

1. `cmake -DMONTEZUMA_GAME_DIR=/path/to/game`（推荐，CMake 会顺手生成
   `<build>/run-game.sh`）；
2. 环境变量 `MONTEZUMA_GAME_DIR`；
3. 仓库根目录下的 `assets/`（已是 `.gitignore` 的一部分，不会被提交）；
4. 都不用，运行时直接给 EXE 路径。

如果放在 `assets/`，`tools/recompile.sh` 不用任何参数就能找到 EXE；放别处就用
`--exe /path/to/game/TheTreasuresofMontezuma.exe` 告诉它（反编译和运行是两回事，
可以各指各的）。

## 检查

```sh
bash tools/check_game_data.sh /path/to/game
```

它会列出缺了哪些关键文件。缺 `Music/` 时游戏能跑但只有音效没有音乐；
缺 `Data/Gfx/Cursor.tga` 时指针会退回系统箭头。

## 运行时

```sh
./build/montezuma /path/to/game/TheTreasuresofMontezuma.exe
# 或
./build/run-game.sh
```

`HLE_ROOT` 是早期版本用来指定资源根的环境变量，**当前代码不再读取它**：
资源根完全由 EXE 路径决定（EXE 目录被 `chdir` 且映射成 `C:`）。旧脚本里还留着
`HLE_ROOT=...` 的写法，可以删掉，也可以留着，不影响行为。

## 分辨率

`Data/Config/Options.ini` 里的 `Width/Height` 决定 guest 分辨率（默认 1024x768）。
首次运行游戏会自己写回这个文件（会追加重复的 section，属正常行为）。
