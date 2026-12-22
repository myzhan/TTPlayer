# AGENTS.md — TTPlayer 开发约定

当前产品位于 `src/`，使用 C++20 / Qt 6 Widgets / FFmpeg / libarchive；Windows/Linux 输出使用 SDL3，macOS 按 UID 打开 HAL AudioUnit。
修改行为时，应对照 `src/testing` 自检，不能仅以编译成功作为验收。

**用户确认的视觉基线是当前 Qt 深色样式。Windows 中文字体按用户要求优先 Microsoft YaHei UI（普通微软雅黑兜底），独立的时间、百分比、均衡器数字读数用 Segoe UI；中文与数字读数分别按实际字体度量；Windows 基础/正文/小读数字号为 12/11/10 pt，标题为粗体 12 pt（相对原字号统一减 1 pt），保留既有字重。所有品牌入口统一使用 AppIcon 耳机图标，音量读数修复只调整控件内部间距。macOS/Linux 字体及其余配色、布局、透明度规则和控件外观保持不变。**

## 必须遵守

- Debug、Release 都必须 0 error / 0 warning。CMake 已开启 GCC/Clang 的 Wall/Wextra/Wpedantic 和 MSVC 的 W4。
- 全量自检（双构型 `selftest.sh all`）必须 0 FAIL，但它只在提交后 CI 与发布前跑；本地改动只跑 `affected` 或点名 suite，相关档必须 0 FAIL。报告实际 PASS / SKIP 数与环境。不得用增加重复断言的数量冒充覆盖对齐。
- 验证必须按影响面精准挑档：自检跑 `./scripts/selftest.sh affected` 或点名 suite，linter 跑 `python3 scripts/lint.py all`（只查改动）；不因无关改动顺手跑全量 `selftest.sh all` 与 `lint.py all --all`，全量留给 CI 与发布前。报告实际跑过的档与 PASS / SKIP 数。
- 自检、截图、打包探针必须隔离用户存档（`TTPLAYER_QT_STATE` 指到临时目录，`state.db` 随同目录隔离），真实用户档前后逐字节一致；不得用旧快照覆盖用户期间的修改。
- 没有明确指示，不 commit、不 push、不打 tag、不发布 Release。
- **永远不 force push**（包括 `--force-with-lease`）。需要修正已推送的历史时，叠新提交而不是 rewrite。CI 修复占用了版本号？叠一个改回版本号的提交即可，不必 squash。
- 音频素材只现场生成到测试目录；不把大音频、构建缓存、打包产物入仓。
- 中文沟通，实测优先；竞态至少重复 30 次，性能改动附测量口径和数据。
- 本文只写开发约定，不写过程记录；修复证据看 git 历史。

## 构建

首次运行先初始化子模块（FFmpeg 冻结在 n9.0；zlib / xz / libarchive / SDL3 / lame /
ogg / vorbis / opus 从源码静态编译）：

```sh
git submodule update --init --depth 1
```

macOS 使用 Qt 6.8.x（含 Core5Compat）、nasm/yasm、`pkg-config` 和 FFmpeg CLI。
部署目标固定 macOS 12.0，所有链接依赖也必须支持 12.0；不能用较新的 Homebrew bottle
再提高最低系统版本来消除链接告警。`CMAKE_PREFIX_PATH` 只需传 Qt 等真正的外部依赖。

### 第三方源码（vendored）

`3rd/` 下的 submodule 是构建输入，不是可选优化（版本以子模块 pin 的 tag 为准）：

| 目录 | 内容 | 用途 |
| --- | --- | --- |
| `3rd/ffmpeg` | FFmpeg 9.0 | 解码，由 `scripts/build_ffmpeg*.sh` 现编静态库到 `3rd/ffmpeg-build/` |
| `3rd/zlib` | zlib 1.3.2 | 静态 `zlibstatic`，同时供 libarchive 与 FFmpeg 静态库解析符号（FFmpeg configure 的 `--enable-zlib` 探测仍用系统头） |
| `3rd/xz` | xz 5.8.4 | 静态 `liblzma`：macOS SDK 只带 liblzma.tbd 不带 `lzma.h`，7z / tar.xz 靠它 |
| `3rd/libarchive` | libarchive 3.8.9 | 归档读取（ZIP / TAR.gz,bz2 / 7z），锚定 bzip2 走系统库，其余可选后端全关 |
| `3rd/sdl3` | SDL3 3.4.20 | Windows/Linux 音频设备 IO（`SDL3-static`，不拷 dylib） |
| `3rd/lame` | LAME 3.100（pin commit `1f5cc94`） | MP3 编码：FFmpeg 没有原生 mp3 编码器 |
| `3rd/ogg` | libogg 1.3.6 | Vorbis / Opus 的容器层 |
| `3rd/vorbis` | libvorbis 1.3.7 | OGG Vorbis 编码 / 解码 |
| `3rd/opus` | libopus 1.6.1 | Opus 编码 / 解码 |
| `3rd/fluidlite` | FluidLite `4a01cf1`，LGPL-2.1-or-later | MIDI 按需合成；SF3 开启、stb_vorbis 关闭，静态链接同构型 vorbisfile/vorbis/ogg |
| `3rd/libxmp` | libxmp 4.7.4 `5d4f6aa`，MIT | 只链接 lite 静态目标，支持 MOD/XM/S3M/IT；不使用内部解包器或外部 helpers |
| `3rd/binjnes` | Binjnes `e2f5871`，MIT | 只静态编译 FC 核心，独立进程运行；不初始化上游 GUI 和测试 ROM 子模块 |

`TTPLAYER_VENDORED=ON`（默认）时 CMake 用 `add_subdirectory` 直接编 zlib / xz / libarchive /
SDL3，不再让 `find_package` 去捞 Homebrew/apt/vcpkg 的同类库；libarchive 头直接取
`3rd/libarchive/libarchive/`，不再维护手写子集声明。`-DTTPLAYER_VENDORED=OFF`
才回到系统库兜底，此时头文件也跟开发包走（`archive.h` / `archive_entry.h`），
macOS SDK 只带 tbd，不开 vendored 就得另装 libarchive 开发包。
格式转换用的 LAME / libogg / libvorbis / libopus 走另一条路径：
FFmpeg 在 configure 阶段就要探测它们（`--enable-libmp3lame/-libvorbis/-libopus`），
所以由 `scripts/codec_deps.sh` 在 FFmpeg 之前统一编到 `3rd/codec-build/`（含 `.pc`），
CMake 再用 `-DCODEC_ROOT` 找到并静态链接同一份产物。macOS / Linux 需要 `pkg-config`
（macOS 缺省时会自动生成一个只认本目录 `.pc` 的替身）；MSVC 走 MSYS2 的 `pkgconf`。
新增可选后端前先确认它不会悄悄链上系统动态库（实测 `otool -L` /
`ldd`），否则就一并 vendored 或关掉。构建目录统一在 `build/` 下（Debug `build/`、
Release `build/release/`），不得另开 `build-xxx` 旁路目录。

默认 GM 音色为 MIT 的 FluidR3Mono_GM.sf3 v2.315，由 `scripts/prepare_soundfont.py` 固定 URL、
18726092 字节和 SHA-256 校验后白名单提取到 `build/assets/`。CMake 用 Qt BIG_RESOURCES
嵌入主程序（不进入图标辅助目标）；运行时不联网、不依赖外置音色。损坏缓存明确失败。
LGPL 完整对应源码（含全部静态依赖、本程序源码、构建脚本、音色包缓存）不嵌入各平台安装包，
由 Release 独立附件 `TTPlayer-<ver>-legal.tar.gz` 提供；主包内只装 `LEGAL.txt` 指引文件。
允许替换 LGPL 库并从源码重链接，具体步骤见 docs/development.md；不得去掉这些材料或改标第三方许可。

FFmpeg 源码冻结为 **9.0**（子模块 pin 在 tag `n9.0`）：`scripts/ffmpeg_components.sh` 里的
`FFMPEG_RELEASE` 是唯一版本声明，四个 `build_ffmpeg*.sh` 都会校验 `3rd/ffmpeg/RELEASE`，
不符直接失败。升级要一起改：`git -C 3rd/ffmpeg checkout nX.Y`、改 `FFMPEG_RELEASE`、
重编静态库、同步本文。CI 会打印源码版本与系统 `ffmpeg` CLI 版本；CLI 只用来生成自检素材，
不进入发布物，发布物只链 9.0 的静态库。
语言标准统一 C++20（`.cpp` 与 `.mm` 同档、关 GNU 扩展），只在 CMakeLists.txt 的
`CMAKE_CXX_*` / `CMAKE_OBJCXX_*` 两组变量定义，其他地方不写 `-std=`；升级语言档次只改这两组。

```sh
zsh scripts/build_ffmpeg.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j 4
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j 4
```

Linux 依赖 Qt6 Widgets/Network/Core5Compat/Concurrent/DBus、FFmpeg CLI、`pkg-config` 和
`zlib1g-dev`（仅给 FFmpeg configure 探测），运行 `bash scripts/build_ffmpeg_linux.sh`。
Windows 使用 MSVC 2022、Qt msvc2022_64；MSYS2 只需 `make nasm yasm pkgconf`。
zlib、SDL3、libarchive 与 lame/ogg/vorbis/opus 一样由 `3rd/` 源码现编，不再需要 vcpkg。
初始化 MSVC developer 环境后，在继承该环境的 MSYS shell 中运行 `scripts/build_ffmpeg_msvc.sh`，
再由 CMake 构建。不要混链 MSVC 与 MinGW 的 C++ 库。具体的依赖版本、生成器和安装步骤见
[CI 配置](.github/workflows/ci.yml)。MSVC 的 FFmpeg 脚本默认同时构建 Release（/MD）与
Debug（/MDd），Debug 静态库放在 `3rd/ffmpeg-build/debug/`；CMake 按构型选库。
用 `-DTTPLAYER_VENDORED=OFF` 回落到系统库时，Debug 自检仍需对应运行时的 DLL
在搜索路径上，不能只提供 Release 的 `bin`。
Windows Release 安装由 CMake 把 `ttplayer.exe`、Qt/可再分发 VC DLL 和 `qt.conf` 放在发布根目录；Qt 插件保留 `plugins/platforms` 等子目录，Linux 的 bin 布局与 macOS bundle 不变。不得依赖
用户预装 VC Redistributable、附安装器代替 DLL，或发布 `debug_nonredist`。打包后运行
`python scripts/package.py --verify-windows build/dist`，核对目标进程实际加载的是包内 CRT；
Windows 10+ 的 UCRT 等系统组件仍由系统提供。Windows exe 图标必须由构建期复用 AppIcon
生成并嵌入资源，不能只设置运行时窗口图标；副面板使用主窗所属工具窗，任务栏只保留主窗口。
打包探针还须使用 `windows` 平台插件检查真实 HWND 与图标，不能以 offscreen 代替。
Windows 字体后端固定为 FreeType：Qt 部署完成后在 `qt.conf` 的 `[Platforms]` 下添加
`WindowsArguments = fontengine=freetype`，保留原有 `[Paths]`；Windows 字号按上述约定减 1 pt，字体族、字重和透明度规则不变。

### 运行当前 Qt 版

macOS 和 Linux 的普通单构型构建生成 `build/ttplayer` 和 `build/release/ttplayer`。Windows 使用 Visual Studio 多构型生成器时，可执行文件位于构建目录的 `Debug` 或 `Release` 子目录。可先运行 `--version` 确认输出包含 Qt 版本和架构。macOS 打包与启动使用：

```sh
python3 scripts/package.py
build/dist/ttplayer.app/Contents/MacOS/ttplayer --version
open build/dist/ttplayer.app
```

打包目录是 `build/dist/`（构建产物统一在 `build/` 下：Debug 用 `build/`、Release 用 `build/release/`、
打包用 `build/package/` 与 `build/dist/`）。更新 README 配图前，请按[界面截图说明](docs/screenshots/README.md)隔离存档、准备示例曲库并核对截图内容。

## 代码检查

规则在 `.clang-format` 与 `.clang-tidy`，工具固定 18.1.8（与 CI 的 LLVM 18 对齐）：

```sh
pip install clang-format==18.1.8 clang-tidy==18.1.8
python3 scripts/lint.py all --all      # 整仓：src/ 全部文件 + 全部编译单元（与 CI 同口径）
python3 scripts/lint.py all            # 只查改动行/改动文件，提交前快速自查
python3 scripts/lint.py format --fix --all   # 一次性整仓重排（改规则后跑）
```

- 门槛：`src/` 整仓 0 告警。格式与静态检查都已还清历史债，CI 跑全仓，新增任何不合规行直接挂。
- 检查范围只含 `src/`：`docs/` 是证据快照，`3rd/` 是第三方，不参与。
- 新增/关闭一条检查时，把理由写进 `.clang-tidy` 注释，不留“不知道为什么关”的项。
- tidy 依赖 `build/compile_commands.json`（CMake 默认已开）；CI 用 `--build-dir build-ci`。
- 构建时顺带跑：`-DTTPLAYER_CLANG_TIDY=ON`（默认关，比编译慢一个量级）。

## 验证入口

```sh
./scripts/selftest.sh                     # smoke: lyric / playback / spectrum
./scripts/selftest.sh affected            # 本地首选：按改动文件挑档
./scripts/selftest.sh UI SYSTEM           # 影响面明确时直接点名 suite
./scripts/selftest.sh review gapless gain
./scripts/selftest.sh all                 # 只在 CI / 发布前跑，本地不跑
./scripts/selftest.sh all release         # 发布前双构型
ctest --test-dir build --output-on-failure   # 跑全部注册 suite，同样归 CI / 发布
python3 scripts/package.py               # 只生成本地 build/dist，不发布
```

### 本地只跑精准档

本地验证要精准，不为求稳反复跑全量：

- 改完先 `./scripts/selftest.sh affected`；已知影响面时直接点名 suite（如改电平/频谱就 `./scripts/selftest.sh UI`，改持久化就 `SYSTEM SAVE`）。
- 挑档存疑时用 `TTPLAYER_DRYRUN=1` 看清单，或用 `TTPLAYER_AFFECTED_FILES` 直接传路径复核；不要用全量兜底。
- 跨层改动（持久化格式、输出链、线程生命周期）要把相关 suite 一并点名，仍不跑 `all`。
- 全量只留两处：提交后 CI（`.github/workflows/ci.yml` 的 Full selftest，Linux/Windows 双构型）与发布前的双构型全量 + 打包版冒烟；改输出链额外跑打包版全量与 ASan/UBSan。
- linter 同理：`python3 scripts/lint.py all` 只看改动行与改动文件；`--all` 整仓只在 CI、发布前或明确要整仓清零时跑，不因无关改动重扫全仓。
- 本地验收报告写实际跑过的档与 PASS / SKIP，不拿全量 PASS 数当本地交付证据。

统一实现是 `scripts/selftest.py`，可在 Windows 直接用 Python 调用。
默认每次增量构建当前源码；指定 `TTPLAYER_BIN` 时由调用者保证该二进制已更新。
`TTPLAYER_PROBE` 指定报告目录，其中 `run.json` 保存源码、二进制 SHA-256 和环境。
`TTPLAYER_DRYRUN=1` 只列挑档结果；`TTPLAYER_AFFECTED_FILES` 可直接传待分类的路径。
套件注册表只有 `src/testing/suites.txt` 一处，脚本与 CTest 都读取它。

自检默认 offscreen + SDL dummy。物理输出验证可用 `TTPLAYER_AUDIO_DRIVER=coreaudio`
（macOS），仍必须保留 `TTPLAYER_SILENT_OUTPUT=1`；采样发生在最终静音门之前。
真实设备拔插、锁屏、系统媒体按键和桌面合成应另做实机检查，不把 dummy 当硬件证据。
发布门槛：双构型全量、打包版冒烟；改输出链额外跑打包版全量与 ASan/UBSan。这一档在发布前执行，不在日常改动里执行。
发布产物由 `.github/workflows/release.yml` 生成：推 `v*` tag 会构建 Linux x86_64 / arm64 AppImage、Windows x64 zip、macOS arm64 dmg，四档全部成功才发布 Release；手动 workflow_dispatch 只产出 artifacts。Linux 两档均用原生 runner、同架构容器和官方 Qt 6.8.3：x86_64 在 ubuntu:22.04 容器编译，glibc 门槛保持 2.35；arm64 在 ubuntu:24.04 容器编译，因官方 Qt arm64 二进制要求 glibc 2.39，支持 Ubuntu 24.04+ 等满足该门槛的系统。arm64 的 aqt host / arch 是 `linux_arm64` / `linux_gcc_arm64`，目录为 `6.8.3/gcc_arm64`；系统 Python 使用 venv，不绕过 PEP 668。Linux job 校验 tag 与 `CPACK_PACKAGE_VERSION`、包内 ELF 架构及 glibc 符号门槛；新 arm64 档还跑 Debug / Release 全量自检。Qt 与插件内置，glibc/GL/X11/xcb/DBus 由系统提供；macOS 包为 adhoc 签名、未公证。

## 分层和生命周期

- `src/` 按依赖单向分层，不得反向引用：`models`（纯值对象）→ `media`（解码/归档/格式解析）→
  `audio`（输出/DSP）→ `library`（曲库装配/存档/导入）→ `playback`（播放控制）→ `ui`/`platform`；
  `app`（入口/崩溃/单实例）在最外层，只向下引。唯一的反向边是 `ui/SkinWindow.cpp` → `app/Application.h`
  （把拖入的文件转给外壳）。新建文件先定层再定目录，职责表见 development.md 第 1 节。
- 所有解码走 Decoder / FFmpeg，所有归档走 libarchive 自定义 AVIO；归档不落地解压。
- MIDI/模块经 MidiSequence / SequencedAudioSource 按需输出虚拟 RF64，再走现有 FFmpeg PCM/swr；
  每源独占 synth/xmp，不存整曲 PCM。MIDI 限 32 MiB/100 万事件/24 小时，模块限 64 MiB。
  随机定位重置并真实合成丢弃，最多每 1024 帧检查取消；长度查询不合成。FluidLite 全局 fileapi/SF3
  临时状态只在后台初始化锁内使用，渲染不持全局锁。MIDI 末尾释放踏板/音符并保留 2 秒尾音，模块有限一遍。
  新后端不得改变 URL/identityKey、schema 或输出回调职责；KAR 词复用既有内嵌优先规则。
- 本地、CUE、归档、电台统一 resolver/importer，稳定身份不得互相截断或重造。
- Qt 线程只提交用户意图和 UI 更新；开流、扫描、预取放后台。结果绑定 generation 与取消标志。
- producer 独占 Decoder IO；设备 callback 只消费有界 PCM 环，不做 IO、不等待网络、不分配采样缓冲。
- seek 必须作废在途 PCM 和旧 EOF；切歌、停止、取消均不得被晚回调重新点亮。
- worker 必须有 owner。销毁先取消、收束 worker，最后释放接收对象；SDL 退出晚于引擎析构。
- EQ、音量、RG 与输出参数统一走引擎锁接口；不要重新暴露可由 UI 直接写的 DSP 引用。
- 无缝在输出侧接 PCM，不能退回 EOF 后等 UI 再换曲；切段须携带队列条目身份和各自 RG。
- PlayQueue 仅为内部基础播放上下文，不提供插队、稍后播放或待播面板；浏览页不重建播放上下文，预取与自然推进共用预选 UUID，随机回退沿实际历史。
- 旧现场来源只由 LibraryStore 适配器过滤和重映射；SQLite v1 的 source 列保留兼容，新写恒为 0，不因删除待播能力升级 schema。

## 数据与界面

- registry、默认列表成员、媒体库扫描贡献互相独立。离线根目录不能当作确认删除。
- 存档是 SQLite（`state.db`）：设置/列表/现场分表存，写操作走事务；`saveResume` 每 5 秒及暂停/停止只写现场表，不重写整库。
- 存档位置：macOS/Linux 在 AppDataLocation；Windows 是绿色版，库与 `ttplayer.exe` 同目录（不写 `%APPDATA%`），整个文件夹可拷贝/删除。Windows 首启会把 `%APPDATA%/TTPlayer` 的旧 `state.db`（含 `-wal`/`-shm`）或旧 JSON 复制过来，不删源文件。
- Windows 单实例锁按 exe 目录区分（同一目录只跑一个，两个拷贝各跑各的），不按 AppData。根目录部署不兼容、不迁移旧 `bin/state.db`，也不修改或删除旧文件；既有 `%APPDATA%` 导入规则保持不变。
- Windows 发布目录必须可写（不要放 `Program Files` 等只读位置）；不可写时 `save` 返回失败并提示，不静默丢。
- 旧 JSON 首次启动自动迁移一次并改名 `.migrated-<时间戳>` 留底；未知顶层键进 `v1_meta` 的 `legacy_unknown`。
- 表名带世代前缀（`v1_settings`、`v1_list_items` 等），前缀必须与 `PRAGMA user_version` 一致。改 schema 三步：全文件把 `v1_` 换成新世代 → 在 `kMigrations` 尾部追一条搬数据的迁移（CREATE 新表 / INSERT SELECT / DROP 旧表）→ `kSchemaVersion` 加一，cpp 里 `static_assert` 会对上数组长度。
- 迁移在一个事务里做，失败回滚并保留原库等下次重试，不自动删档；迁移失败按无存档处理并提示保存失败。更高版本的库只读，不回写。
- 表名版本化之前建的库（裸表名 + user_version=1）首次打开时就地 `ALTER TABLE RENAME` 到 `v1_`，数据不动、版本不递增。
- 每字段宽容读、旧库保守兜底；新增字段必须成对读写（存与取都要改）。
- 保存失败必须反馈；坏档（JSON 或 SQLite）备份失败不得覆盖原文件。
- 搜索先保存选区/滚动现场，退出按身份恢复；搜索删除摘掉可写页引用，媒体库保留。
- 改窗口尺寸/面板划分必须递增 MainWindow 中 kSkinLayoutVersion。
- 主面板 × 直接退出；— 隐藏整组继续播放，恢复仅重开隐藏前可见面板。无托盘平台保留最小化恢复入口。列表、均衡器、歌词标题条不创建最小化/关闭按钮，由主面板分别控制开合；保留标题、拖动、缩放、吸附和浮动。
- 频谱保持 24 fps，隐藏/不可曝光时停绘制及 analyzer；64 柱采用合并路径绘制。
- 保持既有深色 GlassStyle：主窗/播放列表/均衡器/歌词及设置/媒体文件信息/专辑封面的壳、槽、按钮共用同一 alpha，并实时刷新；文字、图片不透明，不使用整体 setWindowOpacity。转换等其余辅助窗仍不透明。SkinMenu 单独绘制背景，alpha=min(1, glassAlpha+0.15)，玻璃关闭时为 1；文字/勾选/箭头不透明，启用项悬停或键盘选中叠 accent 0.28 高亮，全部子菜单经统一工厂创建，托盘原生菜单不变。
- 设置为非模态单实例，重复打开只激活；属性允许多实例且关闭销毁；封面隐藏重开保留会话摆位。三者首次优先在主窗旁侧无遮挡摆位，空间不足时选择最小遮挡且标题可见的位置；吸附后随主窗移动、拖离后独立浮动，所有方位保留自身宽度。辅助成员纳入隐藏/恢复/置顶，使用安全指针与收束定时器；其几何和吸附态不写 panelFrames、不跨重启自动打开，原四面板布局版本与 pl/eq/ly 序列化不变。
- 歌词优先使用音频内嵌文本（MP3 USLT、FFmpeg lyrics 标签及常见别名），缺失/空白时再查外置 `.lrc`；内嵌 LRC 保持同步与 CUE 整盘偏移，纯文本只读可滚动、不虚构时间且不参与校准。复用后台播放/预取的 Decoder 标签，歌词仅会话缓存，不写源文件或存档；未被 FFmpeg 解析的 SYLT 帧不算已支持。
- 收藏以列表时长左侧矢量爱心按 identityKey 单项切换，不放右键菜单；不改变选区/Shift 锚点，不触发播放或拖拽，刷新保留搜索和滚动现场。
- 封面最多解码到 256 px，显示小档 112 px，缓存预算 8 MiB；热路径不重新开音频取图片字节。
- README 面向用户，构建、自检、目录结构只写本文与 docs。
