# patchnar

A NAR (Nix ARchive) stream patcher for Android compatibility. Patches ELF binaries, symlinks, and shell scripts within NAR streams to work with Android's patched glibc.

Based on [patchelf](https://github.com/NixOS/patchelf) and uses it as a library for ELF modifications.

## Features

- **Streaming NAR processing**: Reads NAR from stdin, writes patched NAR to stdout
- **ELF patching**: Modifies interpreters and RPATH for Android glibc compatibility
- **Symlink patching**: Adds installation prefix to `/nix/store/` symlink targets
- **Script patching**: Translates every store path in a shell script, the shebang's among them
- **Path mapping**: Rewrites references to other store paths, in two layers (see below)
- **Static programs**: Lets those for arm64 answer the system calls that Android blocks

## Architecture

patchnar uses C++23 coroutines (`std::generator`) for memory-efficient streaming:

```
┌─────────────────────────────────────────────────────────────────┐
│                    Streaming Pipeline                           │
│                                                                 │
│  ┌──────────────┐    ┌──────────────┐    ┌──────────────┐      │
│  │ Parse NAR    │ -> │ Patch        │ -> │ Write NAR    │      │
│  │ (generator)  │    │ (transform)  │    │ (serial)     │      │
│  └──────────────┘    └──────────────┘    └──────────────┘      │
│                                                                 │
│  Memory: O(max_file) - one file in memory at a time             │
└─────────────────────────────────────────────────────────────────┘
```

## Usage

```console
$ patchnar [OPTIONS] < input.nar > output.nar
```

### Compile-Time Configuration

These are set at build time via `configure`:

| Configure Option | Description |
|------------------|-------------|
| `--with-install-prefix=PATH` | Installation prefix (e.g., `/data/data/com.termux.nix/files/usr`, required) |
| `--with-source-highlight-data-dir=DIR` | Path to `.lang` files (auto-detected) |

### Runtime Options

| Option | Description |
|--------|-------------|
| `--mappings FILE` | Layer 1, byte level: `OLD_PATH NEW_PATH` per line, both of the same length. Applied to all content, ELF `.rodata` included. |
| `--real-mappings FILE` | Layer 2, structural: `OLD_PATH NEW_PATH` per line, any length. Applied after layer 1 to ELF interpreter and RPATH, symlink targets, scripts and shebangs. |
| `--self-mapping MAP` | The path being patched and its new one (`OLD_PATH NEW_PATH`), layer 1 only |
| `--add-prefix-to PATH` | Path pattern to prefix in scripts, besides `/nix/var/`. Repeatable. |
| `--add-lang LANG` | Another Source-highlight language to patch like a shell script, besides `sh.lang` and `zsh.lang`. Repeatable. |
| `--debug` | Enable debug output |
| `--help` | Show help with compile-time constants |

### Example

```console
$ nix-store --dump /nix/store/abc123-hello | patchnar \
    --mappings mappings.txt \
    --real-mappings real-mappings.txt \
    --self-mapping "/nix/store/abc123-hello /nix/store/def456-hello" \
    > patched-hello.nar

# Check compile-time constants
$ patchnar --help 2>&1 | grep -E "(prefix|source-highlight):"
```

## Building

Requires:
- C++23 compiler (GCC 14+ or Clang 18+)
- GNU Source-highlight (>= 3.0)
- Boost (headers, for source-highlight)

### Via GNU Autotools

```console
./bootstrap.sh
./configure \
  --with-install-prefix=/data/data/com.termux.nix/files/usr
make
sudo make install
```

### Via Nix

```console
nix build
# The Nix build automatically passes:
#   --with-install-prefix=${installationDir}
```

## How It Works

### Path Mapping

A patched package has to name the patched forms of its dependencies, in a
way the kernel can resolve: a static program or a raw system call does not
go through the path translation of the Android glibc.

- **Layer 1** (`--mappings`) replaces a store path by a path of the same
  length, byte for byte, wherever it occurs. The caller maps each dependency
  to an alias outside the store, a symlink to its patched form, so offsets in
  binaries stay as they are.
- **Layer 2** (`--real-mappings`) then replaces that alias by the real path
  of the patched form wherever the length may change: ELF interpreter and
  RPATH, symlink targets, scripts, shebangs.

The standard glibc and its Android replacement are one more pair in these
tables. What is left as a plain `/nix/store/` path in those resizable places
gets the installation prefix.

A mapped path is found by its hash, the way Nix finds a reference: 32
characters of its alphabet, wherever they stand. Where the hash is not part
of a whole `/nix/store/<hash>-<name>`, the hash of the patched path is put in
its place, with the name where that fits: a relative symlink
`../../<hash>-<name>/lib/x.so`, a path without its first slash in a `.pyc`, a
directory named after the package. Nothing is left that Nix would count as a
reference to a mapped path, so a patched package never keeps the one it was
made from alive.

### ELF Patching

For regular ELF files:
1. Sets interpreter to `$PREFIX/nix/store/.../ld-linux.so`
2. Rewrites each RPATH entry
3. Applies layer 1 to the whole file

### Static Programs

Android kills an app's process for a system call that its filter for apps
does not let through. The Android glibc answers those in a `SIGSYS` handler. A
static program brings its own libc, and a handler alone would not save it:
libcs make some of these calls with all signals blocked (glibc
`set_robust_list` in every new thread and child process, musl `setgid`).

patchnar therefore changes the code of static arm64 programs, position
independent or not. On arm64 a system call is one instruction, `svc #0`, with
the number in `x8`:

- If the number is loaded right before it and is a blocked one, the `svc`
  becomes its answer: `mov x0, #0` for `setgid` and its relatives, else
  `mov x0, #-ENOSYS`.
- If the number is not certain, the instruction before the `svc` becomes a jump
  to a detour. That looks the number up, and goes back to the `svc` or, with
  the answer, behind it. `accept` becomes `accept4`.

The `svc` stays at its address, because programs compare it with where a
signal hit them (`pthread_cancel` in glibc and musl, QEMU). Nothing but `x0`
changes, neither the flags nor what Go keeps below the stack. The detours are a
segment at the end of the file, whose program header entry replaces a note or
another one that is not needed at run time.

The list of blocked calls is that of Android 12, the strictest version from 12
to 17. A patched program always gets these answers, also as root and on another
system. Code that a program generates at run time is not changed.

For a single file, such as a downloaded program, `patchelf` does the same:

```console
$ patchelf --android-syscalls ./program
```

This has to be the last change to the file: `strip` would drop the detours.

### Symlink Patching

For symlinks pointing to `/nix/store/`: maps the target through both layers
and adds the installation prefix.

### Script Patching

For shell scripts (told by GNU Source-highlight's language map and
inference: extension, shebang, mode line):
1. Maps every path in the file through both layers, wherever it stands
2. Adds the prefix to what is still a `/nix/store/` path and to the other
   configured paths

A file with a shebang in another language gets its shebang patched and
layer 1.

## Integration with nix-on-droid

patchnar is designed for [nix-on-droid](https://github.com/nix-community/nix-on-droid) to enable NixOS-style package grafting on Android:

1. Build packages using standard nixpkgs binary cache
2. Patch a copy of each store path in the environment's closure, as a NAR stream
3. The two mapping layers point each copy at the copies of its dependencies

## License

GNU General Public License v3.0 or later.

Based on patchelf by Eelco Dolstra.

## See Also

- [patchelf](https://github.com/NixOS/patchelf) - The ELF patching library used internally
- [nix-on-droid](https://github.com/nix-community/nix-on-droid) - Nix package manager on Android
- [GNU Source-highlight](https://www.gnu.org/software/src-highlite/) - Used for script tokenization
