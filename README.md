# Avidemux 

Avidemux is a simple cross-platform video editor for Linux, Windows and macOS.

# Download executables

[Latest release](https://github.com/mean00/avidemux2/releases/latest)

[Nightly builds](https://www.avidemux.org/nightly/)

# Build from source

**Avidemux build directory must be located on a case-sensitive file system.**

Out-of-tree build is supported. If build is conducted in-tree, the source
directory has to be located on a case-sensitive file system either.

To get Avidemux source code from the main repository and the translations,
run the following command:
```
git clone --recursive https://github.com/mean00/avidemux2.git && cd avidemux2
```


## Build on Linux

Install build dependencies:

> Debian / Ubuntu and variants:
```
bash createDebFromSourceUbuntu.bash --deps-only
```
> Fedora:
```
bash createRpmFromSourceFedora.bash --deps-only
```
Build Avidemux:
```
bash bootStrap.bash
```
> Alternatively building on Qt5 instead of Qt6:
```
bash bootStrap.bash --enable-qt5
```

The compiled output will be in the `install` subdirectory of the build directory.

Avidemux can be run without installation by means of a start script derived
from the template `run_avidemux_template_qt6.sh`.

1. Make a copy of this script file.
2. If Avidemux has been built in a different location than `${HOME}/avidemux2`,
edit the value of variable `BUILDTOP` to point to the *actual* build directory.
Adjust the value of variable `PREFIX` if necessary.
3. Copy the script to a directory listed in `$PATH` and make it executable.


## Build on macOS

Install [Homebrew](https://github.com/Homebrew/brew)

Install required build dependencies:
```
brew install cmake pkg-config nasm yasm qt xvid x264 x265 libvpx aom opus fdk-aac lame libass mp4v2 a52dec
```
> Alternatively, install the same formulae from the `Brewfile` in the source directory.
> `--force` is required since Homebrew has disabled `fdk-aac` for not meeting its
> license policy, without it the installation of `fdk-aac` fails:
```
brew bundle install --force
```

Build Avidemux (Apple Silicon):  
It may be necessary to install Xcode, not just Command Line Tools, else creation of app bundle fails.

The bootstrap script uses the current working directory as the build directory
and locates the sources relative to its own path. The default macOS file system
is not case-sensitive, so running the script from the source directory aborts with
`Error: build directory file system is not case-sensitive.` The sources can stay
where they are; only the build directory has to be case-sensitive.

1. Create and mount a case-sensitive volume to build in. A sparse image takes
   only as much disk space as its content (about 1.2 GB after a full build), the
   size is an upper limit. The path of the mount point must not contain spaces.
   ```
   hdiutil create -size 30g -type SPARSE -fs "Case-sensitive APFS" -volname AvidemuxBuild ~/avidemux-build.sparseimage
   hdiutil attach ~/avidemux-build.sparseimage
   ```
   Recent macOS versions print a deprecation warning for `hdiutil`, both commands still work.

2. Run the bootstrap script from the mounted volume:
   ```
   cd /Volumes/AvidemuxBuild
   bash /path/to/avidemux2/bootStrapMacOS_Monterey.arm64.sh 2>&1 | tee bootstrap.log
   ```
   The build has succeeded when the last line of the output is `** ALL DONE **`.
   On failure the script prints `** Failed at <step> **`. Compiler errors are in
   `bootstrap.log`, the regular `make` output of each stage is in `/tmp/log<stage>`,
   e.g. `/tmp/logbuildCore`.

3. Collect the results from the build directory:

   | Path | Content |
   |---|---|
   | `Avidemux<major>.<minor>.app` | App bundle as installed by the build, not self-contained |
   | `installer/Avidemux-<version>.app` | Self-contained, ad-hoc signed app bundle |
   | `installer/Avidemux <version> Qt6 <date>_<revision>.dmg` | Disk image |

Useful options, `--help` lists all of them:

| Option | Effect |
|---|---|
| `--rebuild` | Keep existing build directories instead of deleting them, use it to resume after a failure |
| `--nopkg` | Skip making the app bundle self-contained and skip the disk image |
| `--output=NAME` | Custom basename for the disk image |

The script sets `MACOSX_DEPLOYMENT_TARGET` to the version of the installed macOS SDK,
so the binaries are not guaranteed to run on older macOS versions.

The volume can be unmounted with `hdiutil detach /Volumes/AvidemuxBuild` and
mounted again later with `hdiutil attach ~/avidemux-build.sparseimage`.

Build Avidemux (Intel):
```
export MACOSX_DEPLOYMENT_TARGET=$(xcrun --sdk macosx --show-sdk-version)
bash bootStrapOsx_Catalina.bash --enable-qt6
```
On both Apple platforms, the disk image should be generated in the `installer`
subdirectory of the build directory.

Post-installation (Apple Silicon):  
Only if Avidemux has been built on a different Apple Silicon system,
execute the following command to replace ad-hoc signatures of the binaries:
```
sh avidemux/osxInstaller/macos-adhoc-sign-installed-app.sh
```
When Avidemux app has been installed to a non-default location, adjust the value
of `BUNDLE_CONTENT` variable in the aforementioned file accordingly.

## Build for Windows

[Cross-compiling Avidemux on Linux for Windows](https://github.com/mean00/avidemux2/blob/master/cross-compiling.txt)
