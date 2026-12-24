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
brew install cmake ninja pkg-config nasm yasm qt xvid x264 x265 libvpx aom opus fdk-aac lame libass mp4v2 a52dec
```

Build Avidemux (Apple Silicon, macOS Tahoe 26+):  
It may be necessary to install Xcode, not just Command Line Tools, else creation of app bundle fails.
```
bash bootStrapMacOS_Tahoe.arm64.sh
```

The default macOS file system is not case-sensitive. If the script stops because
of that, let it build inside a temporary case-sensitive disk image. The resulting
DMG is copied to the `installer` subdirectory of the current directory and the
image is deleted, also when the build fails:
```
bash bootStrapMacOS_Tahoe.arm64.sh --case-sensitive-image
```

Build Avidemux (Apple Silicon, macOS Monterey–Sequoia):
```
bash bootStrapMacOS_Monterey.arm64.sh
```

Build Avidemux (Intel):
```
export MACOSX_DEPLOYMENT_TARGET=$(xcrun --sdk macosx --show-sdk-version)
bash bootStrapOsx_Catalina.bash --enable-qt6
```
On both Apple platforms, the disk image should be generated in the `installer`
subdirectory of `avidemux2`.

Post-installation (Apple Silicon):  
Only if Avidemux has been built on a different Apple Silicon system,
execute the following command to replace ad-hoc signatures of the binaries:
```
sh avidemux/osxInstaller/macos-adhoc-sign-installed-app.sh
```
When Avidemux app has been installed to a non-default location, adjust the value
of `BUNDLE_CONTENT` variable in the aforementioned file accordingly.

### Installing dependencies without polluting system Homebrew

A `Brewfile` is provided for one-shot installation via `brew bundle`:
```
brew bundle
```

To keep dependencies isolated at the project level (does not touch your system
Homebrew), run the helper script which clones a local Homebrew into
`.local-deps/brew` and installs all required formulae there:
```
bash setupLocalDeps.sh
```
Then pass the resulting prefix to the build script:
```
bash bootStrapMacOS_Tahoe.arm64.sh --local-deps=.local-deps/brew
```

> **Note (Apple Silicon):** Homebrew bottles are compiled for `/opt/homebrew`.
> A local prefix causes most packages to build from source, which can take
> 30–90 minutes. The resulting binaries are fully functional.

## Build for Windows

[Cross-compiling Avidemux on Linux for Windows](https://github.com/mean00/avidemux2/blob/master/cross-compiling.txt)
