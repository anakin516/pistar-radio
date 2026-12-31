"""Build-time helper: expand gzip-compressed font sources before compiling."""

import gzip
import os

Import("env")  # noqa: F821 - provided by PlatformIO's SCons environment

project_dir = env.subst("$PROJECT_DIR")
fonts_dir = os.path.join(project_dir, "src", "fonts")

if os.path.isdir(fonts_dir):
    for name in sorted(os.listdir(fonts_dir)):
        if not name.endswith(".gz"):
            continue
        target = os.path.join(fonts_dir, name[:-3])
        if os.path.exists(target):
            continue
        with gzip.open(os.path.join(fonts_dir, name), "rb") as source:
            with open(target, "wb") as output:
                output.write(source.read())
        print("prepare_fonts: extracted", name[:-3])
