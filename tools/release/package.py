"""Package the x86 Release targets listed by CMake. Requires Python 3 and NSIS 3."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import zipfile


ROOT = Path(__file__).resolve().parents[2]
INSTALL = {
    "zip": "Close 32-bit WACUP, Winamp 2.9x, or Winamp PE. Copy the DLLs and the AVS "
           "folder from this ZIP into the player's Plugins folder, then start the player.",
    "installer": "Run the Tangerine Stream installer, select your players, and click "
                 "Install. Use Add folder to include a portable installation. "
                 "If a selected player is running, Setup waits for it to close.",
}


def readme(package):
    source = (ROOT / "README.md").read_text(encoding="utf-8")
    source, replaced = re.subn(r"(?ms)^## Install\s*\n.*?(?=^## |\Z)",
                               "## Install\n\n" + INSTALL[package] + "\n\n", source)
    if replaced != 1:
        raise ValueError("Expected one Install section in README.md")
    source = re.sub(r"(?m)^\[?!\[[^\]\n]*\]\([^\n)]*\)(?:\]\([^\n)]*\))?[ \t]*$", "", source)
    source = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", source)
    source = source.replace("**", "").replace("`", "").replace(r"\<", "<").replace(r"\>", ">")
    paragraphs = []
    for block in re.split(r"\n\s*\n", source.strip()):
        if block.startswith("#"):
            level, title = block.split(" ", 1)
            paragraphs.append(title + "\n" + ("=" if level == "#" else "-") * len(title))
        else:
            paragraphs.append(textwrap.fill(" ".join(block.splitlines()), width=78,
                                            break_long_words=False, break_on_hyphens=False))
    # Carry the distribution license inside the README.
    paragraphs.append((ROOT / "LICENSE").read_text(encoding="utf-8").rstrip())
    return ("\n\n".join(paragraphs) + "\n").replace("\n", "\r\n")


def nsis_compiler():
    if os.environ.get("MAKENSIS"):
        return os.environ["MAKENSIS"]
    for key in ("ProgramFiles(x86)", "ProgramFiles"):
        candidate = Path(os.environ.get(key, "")) / "NSIS/makensis.exe"
        if candidate.is_file():
            return candidate
    found = shutil.which("makensis")
    if found:
        return found
    raise SystemExit("Install NSIS with x86 Unicode support or set MAKENSIS to its makensis.exe.")


def package(manifest):
    version, file_version, picker, component, avs_plugin, *plugins = manifest.read_text(encoding="utf-8").splitlines()
    avs_plugin = Path(avs_plugin)
    if avs_plugin.suffix.lower() != ".ape" or not avs_plugin.name.isascii():
        raise ValueError(f"Expected an AVS plug-in with an ASCII filename: {avs_plugin}")
    stem = "tangerine_stream_" + version.replace(".", "")
    compiler = nsis_compiler()
    with tempfile.TemporaryDirectory(prefix="release-", dir=manifest.parent) as temp:
        stage = Path(temp)
        dlls = stage / "plugins"
        dlls.mkdir()
        for plugin in map(Path, plugins):
            if plugin.suffix.lower() != ".dll" or (dlls / plugin.name).exists():
                raise ValueError(f"Unexpected or duplicate plug-in in release manifest: {plugin}")
            shutil.copyfile(plugin, dlls / plugin.name)
        archive = stage / (stem + ".zip")
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED,
                             compresslevel=9, allowZip64=False) as out:
            for dll in sorted(dlls.iterdir()):
                if not dll.name.isascii():
                    raise ValueError(f"Classic ZIP filenames must be ASCII: {dll.name}")
                out.write(dll, dll.name)
            out.write(avs_plugin, "AVS/" + avs_plugin.name)
            out.writestr("README.txt", readme("zip").encode("utf-8-sig"))
        installer_readme = readme("installer")
        (stage / "README.txt").write_bytes(installer_readme.encode("utf-8-sig"))
        # NSIS's Unicode RichEdit license page reads UTF-16LE with a BOM.
        (stage / "readme-page.txt").write_bytes(b"\xff\xfe" + installer_readme.encode("utf-16-le"))
        installer = stage / (stem + ".exe")
        subprocess.run([compiler, "/V2", "/WX", f"/DSTAGE={stage}", f"/DOUTPUT={installer}",
                        f"/DPICKER={Path(picker)}", f"/DCOMPONENT={Path(component)}", f"/DVERSION={version}",
                        f"/DAVS_PLUGIN={avs_plugin}", f"/DVERSION_TUPLE={file_version}",
                        ROOT / "tools/release/installer.nsi"], check=True)
        release = ROOT / "release"
        release.mkdir(exist_ok=True)
        for artifact in (archive, installer):
            # The build root may live on a different volume from the checkout.
            with tempfile.NamedTemporaryFile(dir=release, delete=False) as output:
                pending = Path(output.name)
            try:
                shutil.copyfile(artifact, pending)
                pending.replace(release / artifact.name)
            finally:
                pending.unlink(missing_ok=True)
            print(release / artifact.name)


if __name__ == "__main__":
    package(Path(sys.argv[1]).resolve())
