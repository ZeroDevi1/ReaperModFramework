import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "tools"))

from mod_builder import collect_native_sources, discover_mods  # noqa: E402

DLL_NAME = "reaper_mod_framework.dll"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def find_vcvars64() -> Path:
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.exists():
        res = subprocess.run(
            [
                str(vswhere),
                "-latest",
                "-products", "*",
                "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-property", "installationPath",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        install_path = res.stdout.strip()
        if install_path:
            candidate = Path(install_path) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
            if candidate.exists():
                return candidate

    for base in (Path(r"C:\Program Files\Microsoft Visual Studio"), Path(pf86) / "Microsoft Visual Studio"):
        if not base.exists():
            continue
        for candidate in sorted(base.glob("*/*/VC/Auxiliary/Build/vcvars64.bat"), reverse=True):
            if candidate.exists():
                return candidate

    raise FileNotFoundError("未找到 Visual Studio x64 MSVC 工具链 (vcvars64.bat)。")


def build_native_dll(output_dir: Path, mod_specs: list[dict], no_log: bool = False) -> Path:
    vcvars = find_vcvars64()
    output_dir.mkdir(parents=True, exist_ok=True)
    dll_out = output_dir / DLL_NAME

    minhook_c, cpp_sources = collect_native_sources(ROOT, mod_specs)
    framework_inc = ROOT / "framework/native/include"
    minhook_inc = ROOT / "framework/native/third_party/minhook/include"
    reaper_sdk_inc = ROOT / "framework/native/third_party/reaper_sdk"

    with tempfile.TemporaryDirectory(prefix="rmf-build-") as tmp:
        tmp_path = Path(tmp)
        temp_dll = tmp_path / DLL_NAME
        bat_path = tmp_path / "build_dll.bat"

        mh_objs: list[Path] = []
        mh_cmds: list[str] = []
        for idx, c_src in enumerate(minhook_c):
            obj = tmp_path / f"mh_{idx}_{c_src.stem}.obj"
            mh_objs.append(obj)
            mh_cmds.append(
                f'cl /nologo /c /O2 /W3 /MD /DWIN32_LEAN_AND_MEAN /DNOMINMAX '
                f'/I"{minhook_inc}" /Fo"{obj}" "{c_src}"\r\n'
                f'if errorlevel 1 exit /b 1'
            )

        extra_defs = "/DRMF_NO_LOG=1 /DNDEBUG /Gy " if no_log else ""
        extra_link = "/OPT:REF /OPT:ICF " if no_log else ""
        cpp_objs: list[Path] = []
        cpp_cmds: list[str] = []
        for idx, cpp_src in enumerate(cpp_sources):
            obj = tmp_path / f"cpp_{idx}_{cpp_src.stem}.obj"
            cpp_objs.append(obj)
            cpp_cmds.append(
                f'cl /nologo /c /utf-8 /std:c++20 /O2 /W4 /EHsc /MD {extra_defs}'
                f'/DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE '
                f'/I"{framework_inc}" /I"{minhook_inc}" /I"{reaper_sdk_inc}" '
                f'/Fo"{obj}" "{cpp_src}"\r\n'
                f'if errorlevel 1 exit /b 1'
            )

        all_objs = " ".join(f'"{o}"' for o in (mh_objs + cpp_objs))
        link_cmd = (
            f'link /nologo /DLL {extra_link}/OUT:"{temp_dll}" {all_objs} '
            f'user32.lib gdi32.lib gdiplus.lib dwmapi.lib comctl32.lib msimg32.lib shell32.lib ole32.lib\r\n'
            f'if errorlevel 1 exit /b 1'
        )

        script_lines = [
            "@echo off",
            f'call "{vcvars}" >nul || exit /b %errorlevel%',
            *mh_cmds,
            *cpp_cmds,
            link_cmd,
        ]
        bat_path.write_text("\r\n".join(script_lines) + "\r\n", encoding="utf-8")

        mode_tag = " [NO-LOG RELEASE]" if no_log else ""
        print(f"[build] 使用 {vcvars} 编译 {DLL_NAME}{mode_tag} ({len(cpp_sources)} C++ 单元 + MinHook v1.3.4) ...")
        res = subprocess.run(["cmd.exe", "/d", "/c", str(bat_path)], cwd=tmp_path)
        if res.returncode != 0:
            raise RuntimeError(f"MSVC 编译失败，退出码 {res.returncode}")
        shutil.copyfile(temp_dll, dll_out)

    return dll_out


def build_release_zip(output_dir: Path, version: str) -> Path:
    zip_name = f"ReaperModFramework-{version}-win64.zip"
    zip_path = output_dir.parent / zip_name
    with ZipFile(zip_path, "w", compression=ZIP_DEFLATED) as zf:
        dll_path = output_dir / DLL_NAME
        zf.write(dll_path, f"UserPlugins/{DLL_NAME}")
        for extra in ("README.md", "scripts/install.ps1", "scripts/uninstall.ps1"):
            p = ROOT / extra
            if p.exists():
                zf.write(p, extra)
    return zip_path


def main() -> int:
    parser = argparse.ArgumentParser(description="构建 Reaper Mod Framework 原生 x64 扩展")
    parser.add_argument("--mods", nargs="*", help="仅构建指定 Mod ID 列表（默认全部启用 Mod）")
    parser.add_argument("--no-log", action="store_true", help="编译无日志 Release 版本（编译期剔除全部日志文件与健康报告写入）")
    parser.add_argument("--release-zip", metavar="VERSION", help="同时生成 Release 压缩包（如 v0.1.0）")
    args = parser.parse_args()

    mod_specs = discover_mods(ROOT / "mods", args.mods)
    if not mod_specs:
        raise RuntimeError("未发现任何可构建的 Mod（请检查 mods/*/mod.json）")

    print("[mods] 已发现启用 Mod: " + ", ".join(f"{m['id']} (p={m.get('priority', 100)})" for m in mod_specs))

    output_dir = ROOT / "dist"
    dll_path = build_native_dll(output_dir, mod_specs, no_log=args.no_log)
    print(f"[ok] Native DLL: {dll_path}")
    print(f"     SHA-256:    {sha256_file(dll_path)}")

    if args.release_zip:
        zip_path = build_release_zip(output_dir, args.release_zip)
        print(f"[ok] ReleaseZip: {zip_path}")
        print(f"     SHA-256:    {sha256_file(zip_path)}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
