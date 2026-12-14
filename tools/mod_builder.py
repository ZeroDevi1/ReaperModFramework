import json
from pathlib import Path


def discover_mods(mods_root: Path, selected_ids: list[str] | None = None) -> list[dict]:
    if not mods_root.exists():
        return []

    selected = set(selected_ids) if selected_ids else None
    specs: list[dict] = []
    seen_ids: set[str] = set()

    for mod_dir in sorted(p for p in mods_root.iterdir() if p.is_dir()):
        manifest = mod_dir / "mod.json"
        if not manifest.exists():
            continue
        data = json.loads(manifest.read_text(encoding="utf-8"))
        mod_id = data.get("id", "").strip()
        if not mod_id:
            raise ValueError(f"{manifest} 缺少必填字段 id")
        if mod_id in seen_ids:
            raise ValueError(f"发现重复 Mod ID: {mod_id}")
        seen_ids.add(mod_id)

        if selected is not None:
            if mod_id not in selected:
                continue
        elif not data.get("enabled", True):
            continue

        data["_dir"] = mod_dir
        specs.append(data)

    if selected is not None:
        missing = sorted(selected - {s["id"] for s in specs})
        if missing:
            raise ValueError(f"未找到指定的 Mod ID: {', '.join(missing)}")

    specs.sort(key=lambda m: (int(m.get("priority", 100)), m["id"]))
    return specs


def collect_native_sources(root: Path, mod_specs: list[dict]) -> tuple[list[Path], list[Path]]:
    mh_root = root / "framework/native/third_party/minhook/src"
    minhook_c = sorted(mh_root.rglob("*.c"))

    framework_cpp = sorted((root / "framework/native/src").glob("*.cpp"))
    mod_cpp: list[Path] = []
    for spec in mod_specs:
        mod_dir: Path = spec["_dir"]
        native_cfg = spec.get("native", {})
        for rel in native_cfg.get("sources", []):
            src_path = (mod_dir / rel).resolve()
            if not src_path.exists():
                raise FileNotFoundError(f"Mod '{spec['id']}' 声明的源码不存在: {src_path}")
            mod_cpp.append(src_path)

    return minhook_c, framework_cpp + mod_cpp
