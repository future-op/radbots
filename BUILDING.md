# Building RadBots from source

RadBots is a patch against Ritual Entertainment's SiN 1.10 game DLL source
(the release that builds `gamex86.dll`, `GAME_API_VERSION` 13). This package
does not include that source. Start from your own copy.

The DLL in this package is the v22 build. It was built on Linux with the
MinGW-w64 32-bit cross compiler, GCC 14 (`i686-w64-mingw32-g++`).

## 1. Get the source

Unpack your copy of the SiN 1.10 source. The game source directory is the one
that contains `g_main.cpp`, `game.def`, `actor.cpp`, and the other game files,
all in one flat folder. Work on a copy.

## 2. Fix four file names (Linux and other case-sensitive systems)

The original source uses some upper-case file names, but the code includes them
in lower case. Windows does not care. On Linux the compiler does, so rename:

```bash
cd /path/to/SiN_110_Source
mv LINKLIST.H linklist.h
mv PlayerStart.cpp playerstart.cpp
mv PlayerStart.h playerstart.h
mv README.md readme.md
```

Only the names change. On Windows you can skip this step.

## 3. Apply the patch

From inside that game source directory:

```bash
patch -p1 < /path/to/radbots/radbots.patch
```

The patch uses the source's original Windows (CRLF) line endings. GNU `patch`
on Linux handles that. If a tool complains about line endings, do not convert
the source to Unix line endings before applying.

The patch:

- adds `bot.cpp` and `bot.h` (also included separately in `src/`)
- changes 30 original game files

Most of those 30 changes are small portability fixes so the 1998 source builds
with MinGW GCC: lower-case `#include` names, `const` on some reference
parameters, and removing `inline` from a few out-of-line definitions. One
template function, `PathFinder<Heuristic>::CreatePath`, is moved from
`navigate.h` to `path.h` to break an include cycle under GCC. The bot hooks
themselves are in `g_main.cpp`, `g_spawn.cpp`, and one declaration in
`g_local.h`.

## 4. Build

Install the 32-bit MinGW-w64 compiler. On Debian or Ubuntu:

```bash
sudo apt install g++-mingw-w64-i686
```

Then, from the patched source directory:

```bash
/path/to/radbots/build.sh
```

Or pass the source directory:

```bash
/path/to/radbots/build.sh /path/to/SiN_110_Source
```

The result is `gamex86.dll` in the source directory. It is a 32-bit Windows
DLL that exports `GetGameAPI` and imports only `KERNEL32.dll`, `msvcrt.dll`,
and `WINMM.DLL`.

## 5. About the checksum

A normal rebuild with `build.sh` will usually not have the same MD5 as the
included `gamex86.dll`, and it can also be a slightly different size. The
linker writes the build time into the PE header timestamp, the export
directory timestamp, and the PE checksum. It can also choose a different
image base, and the order and names of the object files and the output file
affect how the linker lays the DLL out. Those are build details. The bot code
is the same.

The included DLL is 3,101,321 bytes, MD5 `2b7371b5a6c3b354ba4c5e919930bed9`.
Applying this patch to a fresh copy of the original SiN 1.10 source and
building with `build.sh` produced MD5 `082831311c7970d5a82e9cd9cac8a377`
(3,101,301 bytes). A rebuild matched the included DLL except for 6 bytes,
all in the timestamp and checksum fields, only when the bot source file name,
the link order, the output file name, and the image base matched the v22 build.

Because the layout can differ, zeroing the timestamp and checksum fields is
not always enough to compare a normal `build.sh` rebuild with the included
DLL. The practical check is that the patch applies cleanly and the build
produces a 32-bit `gamex86.dll` that exports `GetGameAPI`.

## What the patch contains

`radbots.patch` touches 32 files: the new `bot.cpp` and `bot.h`, and 30
modified original files.

With 3 lines of context, the modified original files contribute 136 removed
lines and 599 unchanged context lines. Most of the patch is the new bot code:
`bot.cpp` is 6,691 lines and `bot.h` is 35 lines. `bot.cpp` and `bot.h` are
new code. They include SiN headers and call game functions, but they are not
copies of Ritual source files.

The four file renames in step 2 are not inside the patch, because a rename
would otherwise have to carry the whole file.
