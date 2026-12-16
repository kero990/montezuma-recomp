# 重编译生成的 C 代码（RECOMPILED_CODE）

## 它是什么

`src/game/recomp/gen/` 里那 400 多个 `.c` 文件，是把游戏可执行文件
（`TheTreasuresofMontezuma.exe`）逐函数翻译成 C 的产物：每个 guest 函数变成一个
C 函数，x86 寄存器变成全局 `uint32_t`（`g_eax`、`g_ecx`…），访存经
`ADDR(va) = va + RECOMP_MEM_BASE`。

- 41 个大文件是翻译器的原始输出，最大 79 MB / 上百万行；
- `split/` 是按函数边界切开后的 410 个文件，**构建实际用这一份**：
  gcc 15 在 79 MB 的单个翻译单元上会 ICE（RTL/GIMPLE 段错误），切开后按
  `-O0` 编译，峰值内存可控。

它是对游戏可执行文件的衍生翻译，和游戏本体一样不是自由作品，所以：

> **本仓库不包含 `gen/` 下的任何 `.c`，只包含 `gen/MANIFEST.sha256`
> （412 个文件的清单 + SHA-256）。**

也因此，构建**必须**从你自己的 EXE 重新生成这棵树 —— 这就是仓库里那套
`tools/recompile.sh` 存在的理由。

## 一键生成

前置两样东西，都来自你这边：

| 需要 | 从哪来 |
|---|---|
| `TheTreasuresofMontezuma.exe` | 你自己的游戏安装目录，放到 `assets/` 或 `--exe` 指过去 |
| pcrecomp 工具链 | `git clone https://github.com/sp00nznet/pcrecomp`（MIT） |

再加一个 Python 依赖：`python3 -m pip install capstone`。

然后：

```sh
tools/recompile.sh                       # 自动找 ../pcrecomp
tools/recompile.sh --pcrecomp /path/to/pcrecomp
PCRECOMP=/path/to/pcrecomp tools/recompile.sh
```

整条链是（脚本按这个顺序跑，任何一步出错就停）：

```
EXE
 ├─ pcrecomp lift       → gen/recomp_NNNN.c + recomp_funcs.h + recomp_dispatch.c
 ├─ tools/split_gen.py  → gen/split/recomp_NNNN_MM.c
 ├─ tools/patch_jmp.py  → 3 处 setjmp/longjmp 落地垫
 ├─ tools/patch_eh.py   → 1 处 C++ EH 落地垫
 ├─ tools/patch_dispatch.py → 手工 lift 的函数进表
 └─ tools/verify_gen.py → 与本仓库测试过的树逐文件比对
```

lift 约 5 分钟（16,364 个函数），其余步骤合计几秒。

### 三步后处理为什么不能省

翻译器只做"机器翻译"，它不知道这个游戏在运行时需要什么。三处补丁都是**按 guest
VA 定位**的，和文件切分无关（脚本扫描 `split/` 找函数，不写死文件名）：

| 步骤 | 补什么 | 不补会怎样 |
|---|---|---|
| `split_gen.py` | 按函数边界切分 | gcc 在 79 MB 单元上 ICE |
| `patch_jmp.py` | `sub_00568AA2` / `sub_0056948E` / `sub_00575E02` 里的 `setjmp` 落地垫 | guest 的 `longjmp` 落不到函数中间，直接失效 |
| `patch_eh.py` | `sub_004A4A80` 的 catch funclet 入口 | 捕获到的 C++ 异常无法恢复，进程退出 |
| `patch_dispatch.py` | `montezuma_patch.c` 里手工 lift 的函数（当前 1 个：`0x00595D69`） | `_initterm` 调到它时 `ICALL: unresolved`，`SetUnhandledExceptionFilter` 不生效 |

`montezuma_patch.c` 是唯一"手写"的 guest 代码，因为翻译器的函数发现走
call/jmp 目标、序言模式和代码段里的指针表，`.CRT$XCU` 数组那种
"地址存起来、经函数指针调用"的条目三类扫描都不覆盖。加新的手工 lift 只需在
那个文件里写 `void sub_XXXXXXXX(void) {`，`patch_dispatch.py` 会自动认出来。

### 版本锁定

步骤里的 VA 是从特定 EXE 里读出来的，所以 `recompile.sh` 先校验 EXE 的
SHA-256（`99c4a6ea…`），不匹配就停 —— 换一个语言版或发行版，地址会整体偏移，
补丁会落到错误的位置。`--force` 可以硬来，但补丁脚本会告诉你哪个 VA 找不到。

同理，pcrecomp 的版本也会影响输出。`verify_gen.py` 用
`MANIFEST.sha256` 告诉你生成的树是否与这里测试过的**逐字节一致**：

- 一致 → 这份源码在它上面验证过，能编。
- 不一致 → 不致命（新版翻译器可能修了 bug、生成更好的代码），但**没有人验证过**，
  编译失败不算本仓库的 bug。对照 `MANIFEST.sha256` 里差异最大的文件，
  通常是翻译器的改动。

### 已知回归：新版 pcrecomp 的 `add esp` 标志快照

实测（2026-11）：用当前上游重新 lift 出的树，42 个文件里 38 个与清单逐字节相同，
0005/0007 只是多一个无害的 label，**0000 多出 15 行**

```c
_flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(4);
```

即 `add esp, 4` 的标志快照（同一个 guest VA `0x004029A7` 被内联了 15 次）。
这样的树**能编译、能启动、能进主菜单，但点"开始寻宝"后必崩**：
`signal 11`，PC 在 `sub_004A4A80` 的 C++ EH 路径上，`ebx=0`，
`si_addr = RECOMP_MEM_BASE + 0`（解引用 guest 空指针）。

机制：那个 `add esp,4` 紧跟 `RECOMP_FLAGS_IN()`（一个 guest 调用之后）。旧版不给它
快照，`_flag_a/_flag_b` 保持调用前那次 `cmp` 的操作数，跨 call 的静态配对 jcc 因此
拿到正确的操作数；新版快照把它们覆盖成 `(esp, 4)`，同一个 jcc 就变成"esp == 4"。

把 0000 换回旧版即恢复正常（已在同一份代码上验证）。

因此：**如果你生成的树与 MANIFEST 不一致，先看 0000 的这 15 行**。要么用生成
MANIFEST 的那一版 pcrecomp，要么把这几行删掉（它们只影响那一个 VA 的 15 个副本）。
在确认之前不要把这种树当成"已验证"。

## 构建期待什么

```
src/game/recomp/gen/
  recomp_funcs.h          所有 lifted 函数的声明（构建时 -include 进每个 .c）
  recomp_dispatch.c       间接调用分发表 + 二分查找（含 recomp_dispatch_count）
  split/recomp_XXXX_YY.c  410 个函数体文件
  MANIFEST.sha256         清单（被 git 跟踪）
```

`recomp_dispatch_count` 是硬编码的数字（本树 16,365 = 16,364 个 lifted +
1 个手工），必须和函数体文件配套 —— `patch_dispatch.py` 每次按表项数重算，
不靠 `+1`，所以重复运行不会漂移。

## 单独校验

```sh
python3 tools/verify_gen.py                       # 默认位置
python3 tools/verify_gen.py --gen /path/to/gen    # 在别处的树
```

输出形如 `412/412 match`；有 `missing`/`differs`/`extra` 就是树不对，
`extra` 指清单外的 `.c`（上次残缺运行留下的）。

不装 Python 也能校验（清单是 `sha256sum` 原生格式）：

```sh
cd src/game/recomp/gen && sha256sum -c MANIFEST.sha256 | grep -v ': OK'
```

## 放在别处

```sh
cmake -B build -DMONTEZUMA_GEN_DIR=/path/to/recomp/gen
```

CMake 在 `recomp_funcs.h` 缺失时直接报错并提示生成命令，不会走到链接阶段才发现。

## 其它构建开关

| 开关 | 作用 |
|---|---|
| `MONTEZUMA_USE_RAW_GEN=ON` | 编 `gen/recomp_*.c` 原始大文件而不是 `split/`（需要这些文件存在，且很可能触发 gcc ICE，仅用于复现问题） |
| `MONTEZUMA_DEBUG_GEN_FILE=<split 下的名字>` | 给单个文件加 `-g1` 行表，崩溃 PC 可用 `addr2line` 映射回 guest VA |
| `MONTEZUMA_RET_CHECK=ON` | 每次 `ret` 校验返回地址哨兵，定位 HLE shim 多弹/少弹参数导致的栈漂移（慢） |

## 为什么 -O0

生成代码是机械翻译，体积巨大（合计 340 MB 文本），`-O2` 会慢很多倍且容易触发
编译器病态行为；`-O0` 下 410 个单元并行编译约十几分钟，产物约 200 MB。
项目自己的代码（`src/`、`vendor/win32hle/`）仍按 `CMAKE_BUILD_TYPE` 优化。
