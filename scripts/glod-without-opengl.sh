#!/bin/sh
# <Luminous> GLOD without OpenGL.
#
# Firestorm's package of GLOD for the Mac (glod-1.0pre3.252621603-darwin64, autobuild.xml) holds libGLOD.dylib with
# two load commands that nothing in it uses: OpenGL.framework and GLUT.framework. The library imports no symbol
# from either (its imports are bound to libc++ and libSystem only), but a load command alone makes dyld load the
# framework into every process that loads the library. Luminous draws with Metal and loads no OpenGL of its own, so
# the copy of libGLOD.dylib inside Luminous.app gets the two commands pointed at libSystem, which the library
# loads already.
#
# This is the whole of Luminous's change to GLOD: no code of GLOD is changed, and nothing is compiled. The two
# commands keep their places and sizes in the file, so the numbers by which the library's imports name libc++ and
# libSystem stay as they are. The script refuses when an import is bound to OpenGL or GLUT (then the load commands
# are needed), and does nothing to a library that has neither command. install_name_tool signs the arm64 part
# again ad hoc, as the linker had signed it.
#
# The GLOD Open-Source License, points 4 and 5: this product is derived from the GLOD library, which is available
# from http://www.cs.jhu.edu/~graphics/GLOD. The modified version is the package's library after this script.
#
# usage: glod-without-opengl.sh <path to libGLOD.dylib>     (the build runs it from viewer_manifest.py)
set -eu
lib="${1:?usage: glod-without-opengl.sh <path to libGLOD.dylib>}"
system=/usr/lib/libSystem.B.dylib
frameworks='/(OpenGL|GLUT)\.framework/'

[ -f "$lib" ] || { echo "glod-without-opengl: no file at $lib" >&2; exit 1; }
linked="$(otool -L "$lib")" || { echo "glod-without-opengl: otool cannot read $lib" >&2; exit 1; }
# the load commands' own spellings of the two frameworks (with or without Versions/A)
names="$(printf '%s\n' "$linked" | grep -E "$frameworks" | sed 's/^[[:space:]]*//; s/ (compatibility version.*//' | sort -u)"
if [ -z "$names" ]; then
    echo "glod-without-opengl: $lib names neither OpenGL nor GLUT; nothing to do"
    exit 0
fi
archs="$(lipo -archs "$lib")" || { echo "glod-without-opengl: lipo cannot read $lib" >&2; exit 1; }
[ -n "$archs" ] || { echo "glod-without-opengl: $lib has no architecture" >&2; exit 1; }
for arch in $archs; do
    imports="$(nm -m -u -arch "$arch" "$lib")" || { echo "glod-without-opengl: nm cannot read $lib ($arch)" >&2; exit 1; }
    bound="$(printf '%s\n' "$imports" | grep -E '\(from (OpenGL|GLUT)\)| _gl[A-Z]| _glut[A-Z]| _CGL' || true)"
    if [ -n "$bound" ]; then
        echo "glod-without-opengl: $lib ($arch) imports from OpenGL or GLUT; left as it is:" >&2
        echo "$bound" >&2
        exit 1
    fi
done
printf '%s\n' "$names" | while IFS= read -r name; do
    install_name_tool -change "$name" "$system" "$lib"
done
if otool -L "$lib" | grep -q -E "$frameworks"; then
    echo "glod-without-opengl: $lib still names OpenGL or GLUT" >&2
    exit 1
fi
echo "glod-without-opengl: $lib no longer loads OpenGL or GLUT"
