# 技术笔记：D3D8 光标、音频、跨架构

README 放不下的细节。都是"为什么会这样"层面的记录，改代码前值得看一眼。

## 鼠标指针是 D3D8 的设备光标

这个游戏的指针不是 Win32 光标，也不是画进画面的 sprite，而是
`IDirect3DDevice8::SetCursorProperties` 交给设备的位图：

- 启动时 `LoadCursorA(NULL, IDC_ARROW)` 只是给窗口类一个占位；
- `Data/Gfx/Cursor.tga` 载入后通过 `SetCursorProperties(hot=(0,0), surface)` 交给设备，
  **只调一次**；
- 之后**从不** `SetCursorPosition`，也**从不** `ShowCursor` —— 硬件光标本来就跟随
  鼠标，且设置位图后默认可见；
- 整帧没有任何跟随指针的 32x32 四边形（`MONTEZUMA_RECTTRACE` 抓 40000 个矩形可验证），
  `DrawPrimitiveUP` / `CopyRects` 也不参与，所以在画面里找不到它是正常的。

对应实现：D3D8 的设备光标**就是**指针，它在宿主侧的对应物是窗口系统的光标，
所以 `vendor/win32hle/screen.c` 用 `SDL_CreateColorCursor` + `SDL_SetCursor` 把它
交给窗口系统，而不是自己往画面里合成一个矩形。

- 位图按内容+热点哈希，只有游戏重写 surface 才重建 `SDL_Cursor`（60 次/秒的
  present 只花一次哈希）；
- 热点越界会夹到图内（SDL 拒绝越界热点）；
- alpha 全 0 的位图按不透明处理（少数 32bpp 光标面不填 alpha，看不见的指针更糟）；
- `SetCursorPosition` 只记录不转发：指针归窗口系统，从游戏内部 warp 桌面指针会和
  用户的手抢（本作也从不调用它）；
- 设备光标可见时优先于 guest 的 Win32 光标，与真实运行时的层次一致。

**只有一种指针**：`Cursor.tga`（32x32、热点 (0,0)、金色箭头）。
`Data/Gfx/CursorAdd.bmp` 是 128x128 的径向光晕（加色贴图），不是第二种箭头；
`Options.ini` 的 `Cursor=` 改成 `system` 也不改变这条路径。

通道顺序的坑：D3D 的 A8R8G8B8 在内存里的字节序是 `B,G,R,A`，正好等于 SDL 在小端
主机上的 ARGB8888，位图要**原样**交给 `SDL_CreateRGBSurfaceFrom`。若逐像素重排成
`R,G,B,A` 却仍用 `0x00FF0000` 当 R 掩码，红蓝互换——金色箭头会变成青色。

验证：截图工具（import/xwd）都不含光标，唯一办法是 `XFixesGetCursorImage`
（`tools/curprobe.c`，用法见 `tools/README.md`）。本作读出的光标与 `Cursor.tga`
逐像素一致（428 个不透明像素，均值 RGB (142,116,56)）。

### 回退：guest 的 Win32 光标

`screen.c` 默认假设游戏自绘光标，开窗时 `SDL_ShowCursor(SDL_DISABLE)`；宿主若要显示
guest 的 Win32 光标，注册 `hle_screen_cursor_hook`（本作在 `src/main.c` 注册
`hle_cursor_shown`，作为设备光标不可用时的回退）。

回退时不能用 `SDL_GetDefaultCursor()`：SDL 在 X11 上把默认光标实现为 `driverdata = None`，
`X11_ShowCursor` 对 `None` 的处理是 `XUndefineCursor` —— 窗口取消自己的光标定义，
于是继承根窗口的（那个大 X 号）。改用 `SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW)`。
另外 `SDL_SetCursor` 在参数等于当前光标时会提前返回，所以必须在 `SDL_ShowCursor(ENABLE)`
之后重新应用一次。

## 音频：BASS 1.x → SDL2

游戏用 **BASS 1.x**（静态导入 `bass.dll`），不是 winmm。`vendor/win32hle/bass.c`
把它实现成 SDL2 音频后端：

- 音效 `Data/Sfx/*.wav`（RIFF chunk 解析，8/16-bit）
- 音乐 `Music/*.ogg`（Ogg Vorbis，用 vendored 的 `stb_vorbis_impl.h` 解码）

加载时一次性解码成 16-bit 立体声，SDL 回调按 32 通道混音输出（音量 / pan / 循环 /
最近邻重采样）。`BASS_ChannelSetAttributes` 的 `pan=-101` 是"不改 pan"的哨兵值，
不是 -1.0——按 -1.0 处理会把单声道削顶。

`Music/` 必须存在：原始安装包里这 6 首曲子是单独目录，提取资源时容易漏，漏了就只有
音效没有音乐。

### 为什么不用 Linux 的 BASS 本体

un4seen 确实有 Linux 版 BASS（`libbass.so`），但对这个移植没有帮助，反而更麻烦：

1. **版本对不上。** Linux 构建从 BASS **2.4** 开始，1.x 只有 Windows 版。游戏导入的
   20 个函数里有一半是 1.x 独有，2.4 已经删掉或改名：
   `BASS_ChannelSetAttributes`（2.4 拆成 `BASS_ChannelSetAttribute`，参数从
   `freq, volume, pan` 三个 int 变成一个 `attrib, value`）、`BASS_StreamGetLength`
   （→ `BASS_ChannelGetLength`）、`BASS_SamplePlayEx`（2.4 没有对应物，
   要 `BASS_SampleGetChannel` + `BASS_ChannelSetPosition` + `BASS_ChannelPlay` 拼）。
2. **shim 一个都省不掉。** HLE 层的活是"把 guest 对 20 个导入的调用翻译成宿主调用"，
   用不用 libbass.so 都要写这 20 个函数；换成 libbass 只是把函数体从"混音"改成
   "1.x→2.4 参数转换"。省下的是解码器（`stb_vorbis` 一个 vendored 头文件，
   零维护成本）和 118 行混音器，付出的是 20 处 API 语义适配。
3. **引入不可分发的二进制依赖。** BASS 免费仅限非商业用途，许可明确禁止
   sublicense/re-sell，`libbass.so` 不能随源码仓库分发；发行版仓库里也没有包。
   用户得手动下载 `.so` 丢到 `LD_LIBRARY_PATH`，这与"clone 下来就能编译"直接冲突。
4. **SDL2 本来就要装。** 画面已经依赖 SDL2，音频走同一套库不增加任何外部依赖。

保真度上也没有收益：2.4 的 resampler 与 1.x 不同，换过去并不会让声音"更像原版"，
只是把差异来源从"我们的最近邻重采样"换成"上游两个大版本之间的差异"。

将来若遇到用 `BASS_MusicLoad`（MOD/XM/IT）的游戏，才值得重新考虑 —— 那时缺的是
格式解码器，自己做不划算。本作没有用到。

## 跨架构

- guest 内存基址 `RECOMP_MEM_BASE=0x100000000000`（16 TiB）在 48 位用户地址空间的
  x86_64 / aarch64 / riscv64 / loongarch64 上都空闲；若主机是 39 位 VA、iOS 设备或该地址被占，
  `CMakeLists.txt` 在 `ANDROID`/`IOS` 下默认 `MONTEZUMA_DYNAMIC_MEM=ON`（也可显式打开），
  让主机自选基址（慢一点，行为一致）。
- D3D8 的格式编号：`D3DFMT_A8 = 28`、`D3DFMT_L8 = 50`、`D3DFMT_A8L8 = 51`。曾经把 51 当成 A8
  （bpp=1），导致锁定宝石的锁链遮罩（`Chain.png` 的 A8L8 副本）按 1 字节/像素读写：pitch 只有
  一半，解码/拷贝出的遮罩全是隔列条纹，Vulkan 用上它后锁链只剩暗色网点，CPU 则把整格盖成黑块。
  现在 51 按 16 位 L8A8 处理（低字节亮度、高字节 alpha），`sample_tex`、`bpp_of`/`make_surface`、
  `mz_tex_fmt` 三处一致。走 Vulkan 时锁定格还会额外触发一个阶段 0 `SELECTARG1(TEXTURE)` +
  阶段 1 `MODULATE(DIFFUSE,CURRENT)` / alpha `MODULATE(TEXTURE,CURRENT)` 的两阶段状态，它原先
  不在内置 SPIR-V 缓存里而走 CPU 回退（Vulkan 呈现时回退结果不可见），用 `vkprobe` 重新采集后
  内置缓存从 3 对增加到 4 对；`work/vk_shaders.bin`、`work/vk_shaders_src/` 已同步。
- Android 切后台再回来黑屏：暂停时 `ANativeWindow` 被销毁，恢复后 SDL 换上新窗口，但
  `VkSurfaceKHR`/swapchain 仍绑着旧窗口，acquire/present 永久失败。`screen.c` 在
  `SDL_WINDOWEVENT_RESTORED`（`__ANDROID__`）调用 `hle_screen_resumed_hook`，
  `mz_vk_backend.c` 的 `present_surface_recreate()` 用 `SDL_Vulkan_CreateSurface` 重建 surface 并
  重建 swapchain；该钩子仅在 Android 编译。
- 代码里唯一按 ABI 分流的是 `src/crash_trace.c` 的信号上下文
  （x86-64 用 `gregs[REG_RIP]`，arm64 用 `mcontext.pc/sp/regs[29]`）。
- `__rdtsc` 在非 x86 主机上退化为 `clock_gettime(CLOCK_MONOTONIC)` 的纳秒计数
  （`recomp_types.h`），游戏只用它测时间，不要求真实 TSC。
- 三个目标架构都是小端，不需要字节序转换。
- 在 x86 上交叉编译 arm64 才需要 `toolchains/aarch64.cmake`；那个文件里**不要设**
  `CMAKE_SYSROOT`——Debian 的交叉 gcc 自带 sysroot，再叠一个会把
  `/usr/lib/aarch64-linux-gnu` 里的 arm64 SDL2 挡在外面，`find_package(SDL2)`
  会退回去找 x86 的库然后链接失败。

## 诊断开关速查

| 变量 | 作用 |
|---|---|
| `HLE_D3D8TRACE=1` | 每个 D3D8 方法名与参数 |
| `HLE_FILETRACE=1` | guest 每次开文件，以及它被解析到哪里 |
| `HLE_INI_STATS=1` | `.ini` 读取次数与扫描行数（排查旧档重复键导致的逐帧开销） |
| `HLE_CURSORTRACE=1` | 光标相关 API 与设备光标设置 |
| `HLE_MSGTRACE=1` | 窗口消息 |
| `BASS_TRACE=1` / `BASS_DUMP=out.wav` | 音频加载/播放；混音输出写成 wav |
| `MONTEZUMA_DUMP=frames.ppm` | 第 N 帧（`MONTEZUMA_DUMP_AT`）写成 PPM |
| `MONTEZUMA_RECTTRACE` | 记录绘制的矩形，找"画面里哪个 quad 是指针"一类的线索 |
| `HLE_PRESENTTRACE` | 每秒帧数、最长停顿 |
| `MONTEZUMA_PERF` / `MONTEZUMA_PERF_EVERY` | 分阶段帧耗时与每帧 GPU 提交数（性能基线） |
| `MONTEZUMA_VK_STATS` | Vulkan 后端的 shader/纹理缓存命中计数 |
| `MZ_VK_DRAWLOG=1` | 每个三角形的 fvf/stride/纹理尺寸与 key/程序 key（定位崩溃绘制；输出很大） |
| `NATIVE32_TRACE_EH=1` | guest C++ 异常：`RaiseException(0xE06D7363)` 的抛出类型、命中的 catch 帧/funclet、是否恢复成功 |
| `HLE_EXCDUMP=1` | 未处理的 guest 异常：打印 ExceptionInformation（magic / 对象 / ThrowInfo） |
| `HLE_BOOT_PERMISSIVE=1` | 未实现导入变自报名字 stub（默认开） |
| `HLE_KEEPALIVE=1` | 窗口关闭不退出（远程会话断开后还能回来） |

## guest C++ 异常（MSVC EH）

- 游戏用 VC6 静态 CRT 的 `_CxxThrowException` → `RaiseException(0xE06D7363)` 做正常控制流
  （典型：`Quest.sav` 不存在时 `throw 0`，由 `catch (int code)` 记日志并返回 0）。
- `vendor/win32hle/eh32.c` 从 guest 的 `fs:[0]` 链和 FuncInfo 表直接分发：找到覆盖当前
  state 的 try/catch 后执行 unwind，再调用 catch funclet（返回 continuation 地址）。
- lifter 常把 catch funclet 的代码内联进宿主函数体（不注册成独立函数），而它返回的
  continuation（如 `0x004A5A56`）反倒注册了。因此需要两件事配合：
  1. funclet 本身进分发表：`src/montezuma_patch.c` 手写 lift（如 `sub_004A5A3A`），
     `tools/patch_dispatch.py` 会在重新生成后自动注册；
  2. 宿主函数有 EH 落地垫：`tools/patch_eh.py` 在 `sub_004A4A80` 插入 setjmp 垫，
     被 longjmp 回来后在垫里调用 continuation 函数（它负责恢复 `fs:[0]`/callee-saved
     寄存器并 `ret 4`），然后从宿主函数返回。
- 这两步都在生成树里，所以 CI 在恢复/下载 `gen.tar.gz` 后会重跑两个 patch 脚本
  （幂等；旧版垫会被升级）。
- 其余 8–9 个 FuncInfo 的 catch funclet 尚未手写 lift；若之后有别的路径抛异常崩溃，
  先在崩溃日志的 `[ICALL]` 里找 `RaiseException <- 0x00590D84`，再用
  `NATIVE32_TRACE_EH=1` 看命中的 FuncInfo，按同样套路补一个手写 funclet + SITES
  条目即可。

## 反汇编 / lift 侧

- `src/montezuma_patch.c` 是手工 lift 的函数（`_CxxSetUnhandledExceptionFilter` 等），
  改动后要同步 `recomp_funcs.h` 的声明和 `recomp_dispatch.c` 的表与
  `recomp_dispatch_count`（重新生成会重置硬编码的计数）。
- `RET(v, argc)` 的 `argc` **含 this**；少算一个参数会多弹 4 字节，破坏 guest 栈。
  用 `-DMONTEZUMA_RET_CHECK=ON` 可以立刻定位到出问题的 shim。

## INI profile 写入（教程标记）

- `kernel32_ext.c` 的 `WritePrivateProfileStringA` 以前只会追加 `[sec]\nkey=value`，
  与原 Win32 的“就地更新”语义不同；配合读取永远取第一个匹配，游戏在关卡切换时
  反复写入的教程标记（`Settings.ini` 的 `[QuestTut]`）会一直读到初始值 0，已看过的
  教程仍会在后续关卡（例如第 5 大关重复出现 1-1 前置教程）弹出。
- 现在写入会更新首个匹配并删除后续重复键，读取在旧档里取**最后**一个匹配，
  因而旧设备上已经写成 1 的标记会被正确读回，新写入的文件不再膨胀。
  `vendor/win32hle/kernel32_ext_selftest.c` 覆盖“更新不追加”与“旧档重复键读最后值”。
- 诊断：`HLE_INI_STATS=1` 在退出时打印读取次数和扫描行数；旧档含有上千行重复键时，
  逐帧读取多个教程标记会有明显开销，写入一次后文件被压缩可以顺带改善这一点。

## 5-1（l30.lvl）性能观察

- 用 `l30.lvl` 替换 `l1.lvl` 本地复测：开场文字/教程窗体阶段每帧约 780 个三角形，
  几乎全部来自字体图集（`100705C0` / `10068BE0`）的字形绘制，帧时间 42–45 ms；
  这不是 Vulkan cache-miss（`miss=0 cpu=0 shaders=4`），后端耗时仅约 1 ms/帧，
  瓶颈在 guest 逐字形生成绘制命令。关闭该窗体后回到约 100 draw/帧、7–8 ms/帧。
- 早期关卡约 24 draw/帧，5-1 稳态约 100 draw/帧（关卡内容更多），在 iOS 这类
  弱设备上会更明显；不属于本轮引入的回归，若要优化应针对文字批处理而非渲染后端。
