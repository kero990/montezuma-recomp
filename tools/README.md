# tools

不参与构建的脚本。除了 `recompile.sh` 需要一个 Python 3 和 `capstone`
（pcrecomp 的依赖），其余只用标准库或系统已有的 X11。

## 生成代码（从你的 EXE 到可编译的树）

| 工具 | 用途 |
|---|---|
| `recompile.sh` | 一条命令跑完整条链：定位 pcrecomp → lift → 切分 → 三处补丁 → 对照清单校验。这是**唯一**需要你手动跑的脚本，其余由它调用。 |
| `split_gen.py` | 把 41 个原始翻译单元按函数边界切成 410 个，绕开 gcc 15 在 79 MB 单元上的 ICE。先清空 `split/`，避免旧 chunk 重复定义函数。 |
| `patch_jmp.py` | 给 3 个调用 guest `_setjmp3` 的函数加 `setjmp` 落地垫（guest 的 `longjmp` 要落回函数中间）。 |
| `patch_eh.py` | 给 `sub_004A4A80` 的 catch funclet 加入口，让捕获的 MSVC C++ 异常能恢复。 |
| `patch_dispatch.py` | 把 `src/montezuma_patch.c` 里手工 lift 的函数写进 `recomp_funcs.h` 与分发表，并按表项数重算 `recomp_dispatch_count`。函数清单从那个源文件里读，加新 lift 不用改脚本。 |
| `_genpatch.py` | 上面两个补丁脚本共用的定位器：按函数名扫描 `split/`，不依赖文件名。文件切分方式变了也不会失效。 |

全部幂等：重复运行不会叠加补丁，也不会让 `recomp_dispatch_count` 漂移。

## 校验与辅助

| 工具 | 用途 |
|---|---|
| `verify_gen.py` | 把生成树与 `MANIFEST.sha256` 对比：缺哪些、哪些变了、有哪些清单外文件。`--gen DIR` 可指向别处的树。 |
| `check_game_data.sh` | 检查一个目录是不是可用的游戏安装目录（EXE、`Data/`、`Music/`、`bass.dll`），列出缺项。 |
| `curprobe.c` | 用 `XFixesGetCursorImage` 读出 X 服务器此刻会画的指针位图。截图工具（`import`/`xwd`）都不含光标，这是唯一能确认"屏幕上到底是哪种指针"的办法。 |

## curprobe

```sh
cc -O2 -o curprobe tools/curprobe.c -lX11 -lXfixes
DISPLAY=:0 ./curprobe            # 32x32 hotspot 0,0 opaque 428 clear 596 avg 3b8b5d serial 5
DISPLAY=:0 ./curprobe cur.ppm    # 同时写一张合成到白底的 PPM，可与 Cursor.tga 并排看
```

`serial` 变小/变大说明服务器端的指针对象换了；`opaque/clear` 和 `avg` 足以区分
"系统箭头 / 根窗口的 X / 游戏的位图"。想要看得更细，把 PPM 转成 PNG 放大即可
（`python3 -c "from PIL import Image; Image.open('cur.ppm').resize((256,256)).save('cur.png')"`）。
