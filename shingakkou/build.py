"""Shingakkou build driver — Conan 2 + CMake + MSVC.

    python build.py                    # build everything, tests included
    python build.py --test             # build, then run all the tests
    python build.py --install          # build, then stage what the user runs
    python build.py --deploy --game-dir DIR    # build, then ship to the game
    python build.py --test --deploy --game-dir DIR    # ship only if tests pass
    python build.py --clean            # delete the build tree

Release only.  The game is a 32-bit DDSystem binary, so the two halves are
built for different architectures and that is the trap this script exists to
hide: `pipeline_cpp` is x64 (the tools that read the DDP3 archives and call the
API), `proxy_dll` is Win32 because it is injected into the game process as a
sideload `winmm.dll`.  One CMake project cannot hold both, so the root
CMakeLists.txt drives each half as a separate sub-build with its own Conan
profile and toolchain.

One build folder for the whole game:

    build/pipeline/   pipeline_cpp, x64
    build/proxy/      proxy_dll, Win32
    build/install/    what --install stages: bin/ to run, game/ to copy

A bare run builds every binary including the test executables; `--test` also
runs them — the pipeline's UT suites and the DLL's UT/CT/SYSTEM tiers.  When
`--test` and `--deploy` are given together the tests gate the deploy, so a
regression is never shipped.

Deploying (`--deploy`) copies `winmm.dll`, `translation_table.tsv`, and
`menu_patch.bin` into `--game-dir`, and runs `04_patch_menus.exe --verify` when
`Data/sin_sysd.dat` is present.  `03_find_narrative_cg.exe` repacks the game's
narrative CG archives in place separately.  The game folder comes from
`--game-dir`, which has no default because the install path differs per machine
(for the DLsite edition, pass `<install>\\data` next to the inner `神学校.exe`,
not the outer launcher directory).  Set VN_DIST_BUILD to skip the deploy,
because a distribution build stages the artifacts itself and may run where no
game is installed.

This script never calls a paid LLM translation API; translating stays an
explicit, separate action.
"""

import os
import sys
import shutil
import argparse
import subprocess

ROOT = os.path.dirname(os.path.realpath(__file__))
BUILD_DIR = os.path.join(ROOT, "build")
INSTALL_DIR = os.path.join(BUILD_DIR, "install")
CONFIG = "Release"
PRESET = "windows-release"

# The halves, for the steps CMake does not own.  ctest is per sub-build: each
# half has its own binary dir and its own test preset, and a single ctest run
# cannot span the two.  Order matters — the pipeline produces the runtime table
# the DLL reads.
HALVES = [
    ("pipeline_cpp (x64)", os.path.join(ROOT, "pipeline_cpp"),
     "conan-windows-x64-release"),
    ("proxy_dll (Win32)", os.path.join(ROOT, "proxy_dll"),
     "conan-windows-x86-release"),
]


def run(cmd, cwd, check=True):
    print(f"\n> {subprocess.list2cmdline(cmd)}   [{os.path.relpath(cwd, ROOT)}]")
    rc = subprocess.run(cmd, cwd=cwd).returncode
    if check and rc != 0:
        sys.exit(rc)
    return rc


def clean():
    if os.path.isdir(BUILD_DIR):
        print(f"Removing {BUILD_DIR}")
        shutil.rmtree(BUILD_DIR)
    else:
        print("Nothing to clean.")

    # Conan rewrites these on every install and they point into the tree we
    # just deleted; a stale one makes `cmake --preset` fail on a file that no
    # longer exists, which reads like a broken preset rather than a stale one.
    for _, source_dir, _ in HALVES:
        user_presets = os.path.join(source_dir, "CMakeUserPresets.json")
        if os.path.exists(user_presets):
            os.remove(user_presets)


SYNC_JSON_NAMES = (
    "translated_text.json",
    "translation_cache_anthropic.json",
    "translation_cache_gemini.json",
    "nps_reconstruction_map.json",
    "chart_translation_cache.json",
)


def sync_translations():
    """Bidirectionally sync script_output/*.json <-> *.json.enc."""
    out_dir = os.path.join(ROOT, "script_output")
    if not os.path.isdir(out_dir):
        return
    repo_root = os.path.dirname(ROOT)
    enc_bat = os.path.join(repo_root, "encrypt_translations.bat")
    if not os.path.isfile(enc_bat):
        enc_bat = os.path.join(ROOT, "encrypt_translations.bat")
    dec_bat = os.path.join(repo_root, "decrypt_translations.bat")
    if not os.path.isfile(dec_bat):
        dec_bat = os.path.join(ROOT, "decrypt_translations.bat")
    need_decrypt = False
    need_encrypt = False
    for name in SYNC_JSON_NAMES:
        plain = os.path.join(out_dir, name)
        enc = plain + ".enc"
        has_p = os.path.isfile(plain)
        has_e = os.path.isfile(enc)
        if has_e and not has_p:
            need_decrypt = True
        elif has_p and not has_e:
            # Only auto-encrypt if this game already tracks at least one .enc file
            if any(os.path.isfile(os.path.join(out_dir, n + ".enc")) for n in SYNC_JSON_NAMES):
                need_encrypt = True
        elif has_p and has_e:
            p_mtime = os.path.getmtime(plain)
            e_mtime = os.path.getmtime(enc)
            if e_mtime > p_mtime + 2.0:
                need_decrypt = True
            elif p_mtime > e_mtime + 2.0:
                need_encrypt = True
    if need_decrypt and os.path.isfile(dec_bat):
        run(["cmd", "/c", dec_bat, "--dir", ROOT], ROOT)
    if need_encrypt and os.path.isfile(enc_bat):
        run(["cmd", "/c", enc_bat, "--encrypt", "--dir", ROOT], ROOT)


def build_table():
    doc = os.path.join(ROOT, "script_output", "translated_text.json")
    if not os.path.isfile(doc):
        return
    exe = os.path.join(BUILD_DIR, "pipeline", CONFIG, "02_build_tsv.exe")
    tsv = os.path.join(INSTALL_DIR, "game", "translation_table.tsv")
    os.makedirs(os.path.dirname(tsv), exist_ok=True)
    if not (os.path.isfile(tsv) and os.path.getsize(tsv) > 0
            and os.path.getmtime(tsv) >= os.path.getmtime(doc)
            and os.path.getmtime(tsv) >= os.path.getmtime(exe)):
        run([exe, "--rebuild-table", "--dir", ROOT, "--game-dir", ROOT, "--out", tsv], ROOT)
    root_tsv = os.path.join(ROOT, "translation_table.tsv")
    if not os.path.isfile(root_tsv) or os.path.getmtime(root_tsv) < os.path.getmtime(tsv):
        shutil.copyfile(tsv, root_tsv)


def build():
    clean()
    # The root project configures and builds both halves: it runs Conan for
    # each, configures each through its own preset, and builds each in its own
    # binary dir under build/.
    run(["cmake", "--preset", PRESET], ROOT)
    run(["cmake", "--build", "--preset", PRESET, "--config", CONFIG], ROOT)
    build_table()


def has_test_preset(source_dir, preset):
    """A half without a test preset is built but not tested, rather than fatal."""
    rc = subprocess.run(["ctest", "--preset", preset, "-N"], cwd=source_dir,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode
    return rc == 0


def test():
    for label, source_dir, preset in HALVES:
        print(f"\n=== {label}: tests ===")
        if not has_test_preset(source_dir, preset):
            print(f"{label}: no test preset '{preset}' — skipping.")
            continue
        rc = run(["ctest", "--preset", preset, "-C", CONFIG, "--output-on-failure"],
                 source_dir, check=False)
        if rc != 0:
            print(f"\n{label}: TESTS FAILED (rc={rc}) — stopping.")
            sys.exit(rc)


def install():
    print(f"\nInstalling to {INSTALL_DIR}...")
    run(["cmake", "--install", BUILD_DIR, "--config", CONFIG], ROOT)
    build_table()

    patch_src = os.path.join(ROOT, "menu_patch.bin")
    if os.path.isfile(patch_src):
        patch_dst = os.path.join(INSTALL_DIR, "game", "menu_patch.bin")
        os.makedirs(os.path.dirname(patch_dst), exist_ok=True)
        shutil.copyfile(patch_src, patch_dst)

    for folder in ("bin", "game"):
        path = os.path.join(INSTALL_DIR, folder)
        if os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                print(f"  {folder}/{name}")


def deploy(game_dir):
    if os.environ.get("VN_DIST_BUILD"):
        print("[DIST] VN_DIST_BUILD set — skipping deploy to the game folder.")
        return

    sin_sysd = os.path.join(game_dir, "Data", "sin_sysd.dat")
    nested_dlsite_sin_sysd = os.path.join(game_dir, "data", "Data", "sin_sysd.dat")
    if not os.path.isfile(sin_sysd) and os.path.isfile(nested_dlsite_sin_sysd):
        sys.exit(
            f"ERROR: '{game_dir}' is the outer DLsite launcher folder "
            "(found Data\\sin_sysd.dat under its 'data' subfolder).\n"
            'Pass --game-dir "<install>\\data" (next to the inner 神学校.exe) instead.'
        )

    print(f"\nDeploying to {game_dir}...")

    if not os.path.isdir(os.path.join(INSTALL_DIR, "bin")):
        run(["cmake", "--install", BUILD_DIR, "--config", CONFIG], ROOT)

    # From the build tree, not the install tree: --deploy has to work whether
    # or not --install was asked for, and the build tree is always the fresher
    # of the two.
    # The DLL is a hard failure: the usual cause is the game holding it open.
    dll = os.path.join(BUILD_DIR, "proxy", CONFIG, "winmm.dll")
    try:
        shutil.copyfile(dll, os.path.join(game_dir, "winmm.dll"))
    except OSError as exc:
        print(f"COPY winmm.dll FAILED ({exc}) — is the game running? Close it and retry.")
        sys.exit(1)

    tsv = os.path.join(INSTALL_DIR, "game", "translation_table.tsv")
    if not os.path.exists(tsv):
        tsv = os.path.join(ROOT, "translation_table.tsv")
    if os.path.exists(tsv):
        try:
            shutil.copyfile(tsv, os.path.join(game_dir, "translation_table.tsv"))
        except OSError as exc:
            print(f"COPY translation_table.tsv FAILED ({exc})")
            sys.exit(1)
    elif not os.path.exists(os.path.join(game_dir, "translation_table.tsv")):
        print("WARN: translation_table.tsv not in the game folder — "
              "run 02_build_tsv.exe first.")

    patch_src = os.path.join(ROOT, "menu_patch.bin")
    if os.path.isfile(patch_src):
        patch_stage = os.path.join(INSTALL_DIR, "game", "menu_patch.bin")
        os.makedirs(os.path.dirname(patch_stage), exist_ok=True)
        shutil.copyfile(patch_src, patch_stage)
        try:
            shutil.copyfile(patch_src, os.path.join(game_dir, "menu_patch.bin"))
        except OSError as exc:
            print(f"COPY menu_patch.bin FAILED ({exc})")
            sys.exit(1)

    if os.path.isfile(patch_src) and os.path.isfile(sin_sysd):
        patch_menus_exe = os.path.join(INSTALL_DIR, "bin", "04_patch_menus.exe")
        if not os.path.isfile(patch_menus_exe):
            patch_menus_exe = os.path.join(BUILD_DIR, "pipeline", CONFIG, "04_patch_menus.exe")
        run([patch_menus_exe, "--game-dir", game_dir, "--verify"], ROOT)

    print(f"\nDeployed to {game_dir}.")


def main():
    parser = argparse.ArgumentParser(
        description="Build the Shingakkou pipeline (x64) and hook DLL (Win32).")
    parser.add_argument("--test", action="store_true",
                        help="run all the tests after building")
    parser.add_argument("--install", action="store_true",
                        help="stage the user-facing artifacts into build/install")
    parser.add_argument("--deploy", action="store_true",
                        help="copy winmm.dll, translation_table.tsv, and menu_patch.bin to the game folder")
    parser.add_argument("--game-dir",
                        help="game folder to deploy into; required with --deploy")
    parser.add_argument("--clean", action="store_true",
                        help="delete the build tree and stop")
    args = parser.parse_args()

    if args.clean:
        clean()
        return

    # Checked before the build, so a missing --game-dir fails in a second
    # rather than after a full compile.
    if args.deploy and not args.game_dir:
        sys.exit("--deploy needs --game-dir: the install path differs per machine")

    sync_translations()
    build()

    # Tests run before any staging or deploy, so --test gates both.
    if args.test:
        test()

    if args.install:
        install()

    if args.deploy:
        deploy(args.game_dir)

    print("\nDone.")


if __name__ == "__main__":
    main()
