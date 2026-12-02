"""Bring the public repository's folder (github/MP5, https://github.com/globaltexan1/MP5) up to
date with this project: only the native port, never game data (docs/RELEASE_PLAN.md).

    python -I tools/publish_repo.py          # sync and check; then review, commit and push there

This project's own git repository is the ModernGekko template's clone (Dolphin path, other
people's history); MP5 has its own history in github/MP5. This script mirrors the listed paths
into it, replaces what was there (except .git and the lib/marioparty5 submodule), and refuses to
finish if a game file or a personal path is in what it copied.
"""
import re, shutil, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REPO = ROOT / "github" / "MP5"

PUBLISHED = [
    "native",
    "patches/wiicompiled", "patches/aurora",
    "docs/NATIVE_PLAN.md", "docs/NETPLAY_PLAN.md", "docs/RELEASE_PLAN.md",
    "server/lobby/src", "server/lobby/package.json", "server/lobby/package-lock.json",
    "server/lobby/wrangler.toml",
    "tools/build_kit", "tools/build_native.py", "tools/mp5_rel_pack.py", "tools/wiicompiled_project.py",
    "tools/package_release.py", "tools/publish_repo.py", "tools/repo",
    "tools/netplay_local_test.py", "tools/determinism_check.py", "tools/native_shot.py", "tools/native_live.py",
    "tools/native_bench.py", "tools/symbolize_native.py", "tools/profile_report.py", "tools/compare_shots.py",
    "tools/fine_diff.py", "tools/page_diff.py", "tools/remap_native_addresses.py", "tools/sdk_native_coverage.py",
]
ROOT_FILES = {"tools/repo/README.md": "README.md", "tools/repo/gitignore": ".gitignore",
              "tools/repo/gitattributes": ".gitattributes", "native/LICENSE": "LICENSE"}
KEEP = {".git", "lib", ".gitmodules"}
FORBIDDEN_EXT = {".dol", ".rel", ".iso", ".gcm", ".rvz", ".thp", ".tpl", ".mp5state", ".exe", ".dll", ".a",
                 ".obj", ".zip", ".sqlite"}
PERSONAL = re.compile(r"(?i)C:[\\/]+Users[\\/]|G:[\\/]+Games|reallypathetic|@gmail\.com")


def main():
    if not (REPO / ".git").exists():
        sys.exit(f"{REPO} is not a git repository yet")
    for p in REPO.iterdir():
        if p.name not in KEEP:
            shutil.rmtree(p) if p.is_dir() else p.unlink()
    for item in PUBLISHED:
        src = ROOT / item
        if src.is_dir():
            shutil.copytree(src, REPO / item, ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        else:
            (REPO / item).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, REPO / item)
    for src, dst in ROOT_FILES.items():
        shutil.copy2(ROOT / src, REPO / dst)

    problems = []
    for p in REPO.rglob("*"):
        if ".git" in p.relative_to(REPO).parts[:1] or not p.is_file():
            continue
        rel = p.relative_to(REPO)
        if p.suffix.lower() in FORBIDDEN_EXT:
            problems.append(f"{rel}: a {p.suffix} file")
        elif p.stat().st_size > 2 * 2**20:
            problems.append(f"{rel}: larger than 2 MB")
        else:
            text = p.read_bytes().decode("utf-8", "replace")
            m = PERSONAL.search(text)
            if m and p.name != "publish_repo.py":
                problems.append(f"{rel}: personal path or address ({m.group(0)})")
    if problems:
        sys.exit("not publishable:\n  " + "\n  ".join(problems))
    files = sum(1 for p in REPO.rglob("*") if p.is_file() and ".git" not in p.relative_to(REPO).parts[:1])
    print(f"{REPO}: {files} files, checked (no game files, no personal paths)")


if __name__ == "__main__":
    main()
