#!/usr/bin/env python3
"""生成本地可审阅的分发目录 build/dist；不发布、不打 tag。

产物布局：
    build/package/    Release + TTPLAYER_BUNDLE 的 CMake 构建树
    build/dist/       cmake --install 的结果（macOS 为 ttplayer.app）
"""
import argparse
import configparser
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/package"
DIST = ROOT / "build/dist"


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def build_ffmpeg():
    """按平台现编静态 FFmpeg（与 CMake 用的 3rd/ffmpeg-build 同一布局）。"""
    system = platform.system()
    if system == "Darwin":
        run("zsh", "scripts/build_ffmpeg.sh")
    elif system == "Linux":
        run("bash", "scripts/build_ffmpeg_linux.sh")


def build_bundle(destination):
    cmake_args = ["-S", ".", "-B", str(BUILD), "-DCMAKE_BUILD_TYPE=Release", "-DTTPLAYER_BUNDLE=ON"]
    # 多架构 universal 构建：环境变量 TTPLAYER_ARCHS 空格分隔（如 "arm64 x86_64"）。
    archs = os.environ.get("TTPLAYER_ARCHS", "").split()
    if platform.system() == "Darwin" and len(archs) > 1:
        cmake_args.append(f"-DCMAKE_OSX_ARCHITECTURES={';'.join(archs)}")
    run("cmake", *cmake_args)
    run("cmake", "--build", str(BUILD), "--config", "Release", "-j", "4")
    run("cmake", "--install", str(BUILD), "--config", "Release", "--prefix", str(destination))


WINDOWS_CRT = {"msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"}
WINDOWS_QT = {"qt6core.dll", "qt6gui.dll", "qt6widgets.dll"}


def windows_modules(pid):
    """读取目标进程实际加载的 DLL；不在 Python 进程中加载，避免宿主 CRT 干扰。"""
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.restype = wintypes.BOOL
    psapi.EnumProcessModulesEx.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.HMODULE),
                                         wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.DWORD]
    psapi.EnumProcessModulesEx.restype = wintypes.BOOL
    psapi.GetModuleFileNameExW.argtypes = [wintypes.HANDLE, wintypes.HMODULE,
                                         wintypes.LPWSTR, wintypes.DWORD]
    psapi.GetModuleFileNameExW.restype = wintypes.DWORD
    handle = kernel.OpenProcess(0x0410, False, pid)  # QUERY_INFORMATION | VM_READ
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        capacity = 256
        while True:
            modules = (wintypes.HMODULE * capacity)()
            needed = wintypes.DWORD()
            if not psapi.EnumProcessModulesEx(handle, modules, ctypes.sizeof(modules),
                                             ctypes.byref(needed), 3):  # LIST_MODULES_ALL
                raise ctypes.WinError(ctypes.get_last_error())
            if needed.value <= ctypes.sizeof(modules):
                break
            capacity = needed.value // ctypes.sizeof(wintypes.HMODULE) + 32
        paths = {}
        for module in modules[:needed.value // ctypes.sizeof(wintypes.HMODULE)]:
            name = ctypes.create_unicode_buffer(32768)
            if not psapi.GetModuleFileNameExW(handle, module, name, len(name)):
                raise ctypes.WinError(ctypes.get_last_error())
            path = Path(name.value).resolve()
            paths[path.name.lower()] = path
        return paths
    finally:
        kernel.CloseHandle(handle)


def check_windows_modules(modules, app_dir, platform_plugin="qoffscreen.dll"):
    """VC/Qt DLL 来自发布根目录，实际加载的 Qt 插件来自包内对应子目录。"""
    plugins = {path.name.lower(): path.resolve() for path in (app_dir / "plugins").rglob("*.dll")}
    plugin_dirs = {"platforms", "imageformats", "styles", "sqldrivers", "iconengines", "platformthemes",
                   "networkinformation", "tls", "generic", "printsupport", "multimedia"}
    for name, path in modules.items():
        if re.fullmatch(r"(?:msvcp|vcruntime|concrt)140.*\.dll", name) or name.startswith("qt6"):
            if path.parent != app_dir:
                raise RuntimeError(f"VC/Qt 运行时未从包内根目录加载：{path}")
        if name in plugins and path != plugins[name]:
            raise RuntimeError(f"Qt 插件未从包内相应目录加载：{path}")
        if name.startswith("q") and path.parent.name.lower() in plugin_dirs:
            expected = app_dir / "plugins" / path.parent.name / name
            if path != expected or not expected.is_file():
                raise RuntimeError(f"Qt 插件不属于发布包：{path}")
        if name == platform_plugin and path != app_dir / "plugins" / "platforms" / platform_plugin:
            raise RuntimeError(f"Qt 平台插件路径不符：{path}")
    return WINDOWS_CRT.union(WINDOWS_QT, {platform_plugin}).issubset(modules)


def windows_version_strings(exe):
    """从 exe 的版本资源读取系统显示名，不依赖 Qt 窗口标题。"""
    import ctypes
    from ctypes import wintypes

    version = ctypes.WinDLL("version", use_last_error=True)
    version.GetFileVersionInfoSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
    version.GetFileVersionInfoSizeW.restype = wintypes.DWORD
    version.GetFileVersionInfoW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
    version.GetFileVersionInfoW.restype = wintypes.BOOL
    version.VerQueryValueW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR,
                                     ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(wintypes.UINT)]
    version.VerQueryValueW.restype = wintypes.BOOL
    ignored = wintypes.DWORD()
    size = version.GetFileVersionInfoSizeW(str(exe), ctypes.byref(ignored))
    if not size:
        raise RuntimeError(f"Windows exe 缺少版本资源：{exe}")
    data = ctypes.create_string_buffer(size)
    if not version.GetFileVersionInfoW(str(exe), 0, size, data):
        raise ctypes.WinError(ctypes.get_last_error())
    values = {}
    for key in ("FileDescription", "ProductName", "InternalName", "OriginalFilename"):
        value = ctypes.c_void_p()
        length = wintypes.UINT()
        query = "\\StringFileInfo\\040904b0\\" + key
        if not version.VerQueryValueW(data, query, ctypes.byref(value), ctypes.byref(length)) or not value.value:
            raise RuntimeError(f"Windows exe 版本资源缺少 {key}：{exe}")
        values[key] = ctypes.wstring_at(value, length.value).rstrip("\0")
    return values


def verify_windows_metadata(exe):
    """门禁确保任务管理器显示中文名，文件名与内部身份不变。"""
    values = windows_version_strings(exe)
    expected = {"FileDescription": "千千静听", "ProductName": "千千静听",
                "InternalName": "ttplayer", "OriginalFilename": "ttplayer.exe"}
    for key, value in expected.items():
        if values.get(key) != value:
            raise RuntimeError(f"Windows exe 元数据不符：{key}={values.get(key)!r}，应为 {value!r}")
    print("WINDOWS_EXE_METADATA PASS 千千静听")


def verify_windows_ui(exe, env, temporary):
    """用 Windows 平台插件验证图标、真实 HWND 及置顶透明样式，不以 offscreen 替代。"""
    native_env = dict(env, QT_QPA_PLATFORM="windows", TTPLAYER_QT_UI_PROBE="1")
    loaded = False
    with tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace") as log:
        process = subprocess.Popen([exe], cwd=temporary, env=native_env, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 120
            while process.poll() is None:
                if time.monotonic() >= deadline:
                    raise RuntimeError("Windows 原生界面验证超时")
                try:
                    modules = windows_modules(process.pid)
                except OSError as error:
                    if error.winerror not in (299, 6):
                        raise
                else:
                    loaded |= check_windows_modules(modules, Path(exe).parent, "qwindows.dll")
                time.sleep(0.02)
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)
        log.seek(0)
        output = log.read()
    passed = len(re.findall(r" PASS$", output, re.M))
    skipped = len(re.findall(r" SKIP(?:$|[ (])", output, re.M))
    required = {"UI_exe_embedded_icon", "UI_windows_resolved_font", "UI_windows_native_single_taskbar",
                "UI_windows_panel_minimize_restore", "UI_windows_pin_preserves_layered_surface",
                "UI_windows_unpin_preserves_layered_surface", "UI_windows_pin_toggle_30_preserves_surfaces",
                "UI_windows_pin_first_show_inherits", "UI_windows_pin_reopen_inherits",
                "UI_windows_unpin_hidden_panel_reopen", "UI_windows_pin_minimize_restore",
                "UI_windows_pin_background_restore", "UI_windows_unpin_while_hidden_restore",
                "UI_windows_aux_owned_single_taskbar", "UI_windows_aux_pin_30_preserves_surfaces",
                "UI_settings_button_direct_nonmodal", "UI_playlist_properties_multi_instance",
                "UI_cover_reopen_keeps_user_position"}
    completed = set(re.findall(r"^REVIEW_PROBE (\S+) PASS$", output, re.M))
    if (process.returncode or not loaded or not required.issubset(completed) or skipped
            or re.search(r" FAIL(?:$|[ (])", output, re.M)):
        raise RuntimeError(f"Windows 原生界面验证失败（{process.returncode}，包内模块={loaded}）：\n{output}")
    print(f"WINDOWS_NATIVE_UI PASS={passed} SKIP={skipped}")


def verify_windows_qt_conf(app_dir):
    """确保分发包通过 qt.conf 使用用户实测通过的 FreeType 字体后端。"""
    path = Path(app_dir) / "qt.conf"
    config = configparser.ConfigParser(interpolation=None)
    try:
        with path.open(encoding="utf-8-sig") as source:
            config.read_file(source)
    except (OSError, configparser.Error) as error:
        raise RuntimeError(f"Windows 分发的 qt.conf 缺失或无法解析：{path}") from error
    if config.get("Platforms", "WindowsArguments", fallback="").strip() != "fontengine=freetype":
        raise RuntimeError(f"Windows 分发未配置 FreeType 字体后端：{path}")
    defaults = {"Prefix": ".", "Binaries": "bin", "Libraries": "lib", "Plugins": "plugins"}
    for key, expected in {"Prefix": ".", "Binaries": ".", "Libraries": ".", "Plugins": "plugins"}.items():
        value = config.get("Paths", key, fallback=defaults[key]).strip()
        if value != expected:
            raise RuntimeError(f"Windows qt.conf 根布局不符：{key}={value!r}，应为 {expected!r}")
    if not config.has_section("Paths"):
        raise RuntimeError(f"Windows qt.conf 缺少相对路径配置：{path}")
    print("WINDOWS_QT_CONF PASS root/plugins fontengine=freetype")


def verify_windows(dist):
    """原包与用户存档逐字节守卫，所有进程使用隔离存档。"""
    from selftest_guard import fingerprints, STATE_FILES

    app_dir = Path(dist).resolve()

    def state_fingerprints():
        values = fingerprints()
        for root in (app_dir, app_dir / "bin"):
            for name in STATE_FILES:
                path = root / name
                values[str(path)] = hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else None
        return values

    before = state_fingerprints()
    try:
        _verify_windows(app_dir)
    finally:
        if before != state_fingerprints():
            raise RuntimeError("USER_STATE_GUARD FAIL：用户档或旧 bin 存档字节发生变化")
    print("USER_STATE_GUARD PASS")


def _verify_windows(dist):
    """发布门禁：根布局、DLL 齐全、搬动后隔离冒烟与实际模块来源。"""
    if platform.system() != "Windows":
        raise RuntimeError("Windows 分发验证必须在 Windows x64 上运行")
    import struct
    if struct.calcsize("P") != 8:
        raise RuntimeError("Windows x64 分发验证需要 64 位 Python")
    app_dir = Path(dist).resolve()
    verify_windows_qt_conf(app_dir)
    for name in ["ttplayer.exe", *sorted(WINDOWS_CRT | WINDOWS_QT),
                 "plugins/platforms/qoffscreen.dll", "plugins/platforms/qwindows.dll"]:
        if not (app_dir / name).is_file():
            raise RuntimeError(f"Windows 分发缺少 {app_dir / name}")
    for path in app_dir.rglob("*.dll"):
        if re.fullmatch(r"(?:msvcp140(?:_[12])?d(?:_.*)?|vcruntime140(?:_1)?d|concrt140d|ucrtbased)\.dll",
                        path.name.lower()):
            raise RuntimeError(f"发布包包含不可再分发的 Debug CRT：{path}")
    # 去掉开发工具与外部 Qt 的搜索路径；System32 已安装的 VC 仍由下方模块检查识别。
    env = {key: value for key, value in os.environ.items()
           if not key.upper().startswith(("QT_", "QML", "SDL_", "TTPLAYER_"))}
    system_root = Path(os.environ["SystemRoot"])
    env.update(PATH=os.pathsep.join([str(system_root / "System32"), str(system_root)]),
               QT_QPA_PLATFORM="offscreen", TTPLAYER_SELFTEST="1",
               TTPLAYER_SILENT_OUTPUT="1", SDL_AUDIODRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
    probe_root = ROOT / "build"
    probe_root.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="windows-package-", dir=probe_root) as temporary:
        moved = Path(temporary) / "relocated-player"
        shutil.copytree(app_dir, moved, ignore=shutil.ignore_patterns("state.db*", "state.json", "resume.json", "bin"))
        app_dir = moved.resolve()
        verify_windows_qt_conf(app_dir)
        env["TTPLAYER_QT_STATE"] = str(Path(temporary) / "state.json")
        exe = str(app_dir / "ttplayer.exe")
        version = subprocess.run([exe, "--version"], cwd=temporary, env=env,
                                 capture_output=True, text=True, check=True, timeout=30)
        if not re.fullmatch(r"TTPlayer \S+ Qt \S+ x86_64", version.stdout.strip()):
            raise RuntimeError(f"版本输出不符：{version.stdout!r} {version.stderr!r}")
        print(version.stdout.strip())
        verify_windows_metadata(exe)
        with tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace") as log:
            process = subprocess.Popen([exe], cwd=temporary, env=env, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    if process.poll() is not None:
                        log.seek(0)
                        raise RuntimeError(f"打包进程提前退出（{process.returncode}）：{log.read()}")
                    try:
                        modules = windows_modules(process.pid)
                    except OSError as error:
                        if error.winerror != 299:  # DLL 装载尚未完成，下一轮重试。
                            raise
                    else:
                        if check_windows_modules(modules, app_dir):
                            for name in sorted(WINDOWS_CRT):
                                print(f"APP_LOCAL_CRT PASS {modules[name]}")
                            break
                    time.sleep(0.1)
                else:
                    raise RuntimeError("打包进程未在 30 秒内加载完整 CRT 与 offscreen 插件")
            finally:
                if process.poll() is None:
                    process.terminate()
                process.wait(timeout=10)
        verify_windows_ui(exe, env, temporary)
        print("WINDOWS_RELOCATED_PACKAGE PASS")


def source_materials(destination, binary=None, build_info=""):
    """随分发交付完整对应源码、音色缓存与重建说明，允许替换静态 LGPL 组件后重链接。"""
    from prepare_soundfont import verified, URL

    destination = Path(destination)
    destination.mkdir(parents=True, exist_ok=True)
    assets = ROOT / "build/assets"
    package = assets / URL.rsplit("/", 1)[-1]
    if not verified(package):
        raise RuntimeError("对应源码包缺少已校验的默认音色数据包")
    licenses = {
        "FluidLite-NOTICE.txt": ROOT / "3rd/fluidlite/LICENSE",
        "LGPL-2.1.txt": ROOT / "3rd/ffmpeg/COPYING.LGPLv2.1",
        "libxmp-MIT.txt": ROOT / "3rd/libxmp/docs/COPYING",
        "Binjnes-MIT.txt": ROOT / "3rd/binjnes/LICENSE",
        "FluidR3Mono-LICENSE.txt": assets / "FluidR3Mono-LICENSE.txt",
        "TTPlayer-MIT.txt": ROOT / "LICENSE",
    }
    for name, source in licenses.items():
        shutil.copyfile(source, destination / name)

    files = set()
    symlinks = set()
    revisions = {}
    snapshot = ROOT / ".source-manifest.json"
    if snapshot.is_file():
        previous = json.loads(snapshot.read_text(encoding="utf-8"))
        files.update(previous["files"])
        symlinks.update(previous.get("symlinks", []))
        revisions.update(previous["revisions"])
    else:
        def collect(repository):
            revision = subprocess.check_output(["git", "-C", str(repository), "rev-parse", "HEAD"], text=True).strip()
            relative = repository.relative_to(ROOT).as_posix()
            revisions[relative] = revision
            entries = subprocess.check_output(["git", "-C", str(repository), "ls-files", "--stage", "-z"])
            for entry in entries.split(b"\0"):
                if not entry:
                    continue
                fields, name = entry.split(b"\t", 1)
                entry_name = os.fsdecode(name)
                if relative == "3rd/binjnes" and entry_name not in {
                    "LICENSE", "src/cartdb.c", "src/cartdb.h", "src/cartdb.inc.h",
                    "src/common.c", "src/common.h", "src/emulator.c", "src/emulator.h",
                    "src/memory.h", "src/vec.h",
                }:
                    # 只收录编译用的 Binjnes 源码，不分发 ROM 或上游 GUI 依赖。
                    continue
                path = repository / entry_name
                if fields.startswith(b"160000 "):
                    collect(path)
                elif path.exists() or path.is_symlink():
                    relative_name = path.relative_to(ROOT).as_posix()
                    files.add(relative_name)
                    if fields.startswith(b"120000 "):
                        symlinks.add(relative_name)
        collect(ROOT)
        # 本地未提交的新产品源码也必须包含；不收集任意未跟踪的个人文件。
        pending = subprocess.check_output(["git", "-C", str(ROOT), "ls-files", "--others", "--exclude-standard", "-z"])
        for name in pending.split(b"\0"):
            value = os.fsdecode(name)
            if value.startswith(("src/", "scripts/", "packaging/")):
                files.add(value)
    files.add(package.relative_to(ROOT).as_posix())
    # 安装后还要跑 Qt 部署工具与代码签名，两者都会改写主程序字节；这里记录的是链接产物的哈希，
    # 用来识别对应源码，不承诺与分发包内字节逐位相同。
    metadata = {"revisions": revisions, "build": build_info, "files": {}, "symlinks": [],
                "binary_sha256": hashlib.sha256(Path(binary).read_bytes()).hexdigest() if binary else None,
                "binary_sha256_scope": "linked executable, before deployment rewriting and code signing"}
    with tempfile.TemporaryDirectory(prefix="source-materials-", dir=destination) as temporary:
        archive_path = Path(temporary) / "corresponding-source.tar.gz"
        with tarfile.open(archive_path, "w:gz", dereference=False) as archive:
            def add_bytes(name, content):
                info = tarfile.TarInfo("TTPlayer/" + name)
                info.size = len(content)
                info.mode = 0o644
                archive.addfile(info, io.BytesIO(content))
            for name in sorted(files):
                path = ROOT / name
                if Path(name).is_absolute() or ".." in Path(name).parts or not path.resolve().is_relative_to(ROOT):
                    raise RuntimeError(f"对应源码路径越界：{name}")
                if path.is_symlink() or name in symlinks:
                    # Windows 的 Git 可能把链接检出为只含目标路径的普通文件。
                    target = os.readlink(path) if path.is_symlink() else os.fsdecode(path.read_bytes())
                    if Path(target).is_absolute() or not (path.parent / target).resolve().is_relative_to(ROOT):
                        raise RuntimeError(f"对应源码链接越界：{name} -> {target}")
                    info = tarfile.TarInfo("TTPlayer/" + name)
                    info.type = tarfile.SYMTYPE
                    info.mode = 0o777
                    info.linkname = target
                    archive.addfile(info)
                    metadata["symlinks"].append(name)
                    content = os.fsencode(target)
                elif path.is_file():
                    content = path.read_bytes()
                    archive.add(path, arcname="TTPlayer/" + name, recursive=False)
                else:
                    raise RuntimeError(f"对应源码文件缺失：{name}")
                metadata["files"][name] = hashlib.sha256(content).hexdigest()
            for folder, revision in revisions.items():
                add_bytes((Path(folder) / ".source-revision").as_posix(), (revision + "\n").encode())
            add_bytes(".source-manifest.json", json.dumps(metadata, ensure_ascii=False, indent=2).encode())
        archive_path.replace(destination / archive_path.name)
    (destination / "build-info.json").write_text(json.dumps(metadata, ensure_ascii=False, indent=2), encoding="utf-8")
    print("CORRESPONDING_SOURCE", destination / "corresponding-source.tar.gz")


def sign(app):
    """macdeployqt 会改写 bundle，使链接期 adhoc 签名失效；不重签 macOS 会 SIGKILL 掉。"""
    run("codesign", "--force", "--deep", "--sign", "-", str(app))


def export_icon(app, temporary):
    """offscreen 跑一次 app，把图标导出成单张 PNG。"""
    folder = Path(temporary)
    png = folder / "icon.png"
    env = dict(os.environ,
               QT_QPA_PLATFORM="offscreen",
               TTPLAYER_SELFTEST="1",
               TTPLAYER_QT_STATE=str(folder / "state.json"),
               TTPLAYER_QT_ICON_EXPORT=str(png))
    subprocess.run([str(app / "Contents/MacOS/ttplayer")], env=env, check=True)
    return png


def make_icns(app, png, temporary):
    """由单张 PNG 生成 AppIcon.icns：先出 10 档 iconset，再交给 iconutil。"""
    iconset = Path(temporary) / "AppIcon.iconset"
    iconset.mkdir()
    for size in (16, 32, 128, 256, 512):
        for scale in (1, 2):
            name = f"icon_{size}x{size}" + ("@2x" if scale == 2 else "") + ".png"
            run("sips", "-z", str(size * scale), str(size * scale), str(png),
                "--out", str(iconset / name), stdout=subprocess.DEVNULL)
    resources = app / "Contents/Resources"
    resources.mkdir(exist_ok=True)
    run("iconutil", "-c", "icns", str(iconset), "-o", str(resources / "AppIcon.icns"))


def main():
    if platform.system() == "Windows":
        # CI 重定向时默认编码可能是 cp1252，中文路径与元数据统一用 UTF-8 输出。
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
        sys.stderr.reconfigure(encoding="utf-8", errors="backslashreplace")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-windows", type=Path, metavar="DIST",
                        help="仅验证已安装的 Windows 分发目录，不重新构建")
    parser.add_argument("--source-materials", type=Path, metavar="DEST", help="仅生成许可证与完整对应源码包")
    parser.add_argument("--binary", type=Path, help="对应源码所匹配的二进制")
    parser.add_argument("--build-info", default="", help="编译器、Qt 与构型信息")
    args = parser.parse_args()
    if args.source_materials is not None:
        source_materials(args.source_materials, args.binary, args.build_info)
        return
    if args.verify_windows is not None:
        verify_windows(args.verify_windows)
        return
    os.chdir(ROOT)
    build_ffmpeg()
    if platform.system() == "Darwin":
        # macdeployqt 与签名会改写已安装的 Mach-O；每次从干净的安装树开始。
        DIST.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="ttplayer-package-", dir=DIST) as temporary:
            stage = Path(temporary)
            build_bundle(stage)
            app = stage / "ttplayer.app"
            sign(app)
            png = export_icon(app, stage)
            make_icns(app, png, stage)
            sign(app)
            run("codesign", "--verify", "--deep", "--strict", str(app))
            current = DIST / app.name
            backup = stage / "previous.app"
            if current.exists():
                current.rename(backup)
            try:
                app.rename(current)
            except OSError:
                if backup.exists():
                    backup.rename(current)
                raise
    else:
        build_bundle(DIST)
        if platform.system() == "Windows":
            verify_windows(DIST)
    print("Prepared", DIST)


if __name__ == "__main__":
    main()
