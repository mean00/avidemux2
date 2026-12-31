#docker build -t avidemux/avidemux_mxe -f .devcontainer_mxe64/Dockerfile .
FROM debian:trixie

ARG DEBIAN_FRONTEND=noninteractive
ARG USER_UID=1000
ARG USER_GID=1000
ARG USERNAME=mxe

#RUN  sed -i 's/deb.debian.org/192.168.0.9:3142\/deb.debian.org/g' /etc/apt/sources.list.d/debian.sources 
#
#
RUN sed -i '/^Components:/ s/$/ contrib non-free non-free-firmware/' /etc/apt/sources.list.d/debian.sources
#RUN sed -i '/^Components:/ s/$/ contrib non-free non-free-firmware/' /etc/apt/sources.list.d/debian-backports.sources
  #&& sed -i 's/deb.debian.org/192.168.0.9:3142\/deb.debian.org/g' /etc/apt/sources.list.d/debian-backports.sources \
RUN cat <<EOF > /etc/apt/sources.list.d/debian-backports.sources
Types: deb
URIs: https://deb.debian.org/debian
Suites: trixie-backports
Components: main contrib non-free non-free-firmware 
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
EOF

RUN cat <<EOF > /etc/apt/preferences.d/99-backports.pref
Package: *
Pin: release a=trixie-backports
Pin-Priority: 500
EOF

RUN apt-get update && apt-get install -y \
    apt-utils \
    bison \
    build-essential \
    bzip2 \
    ca-certificates \
    ccache \
    check \
    curl \
    cmake \
    flex \
    glslang-tools \
    git \
    git-lfs \
    gperf \
    lcov \
    libbsd-dev \
    libffi-dev \
    libglib2.0-0 \
    libncurses-dev \
    libpixman-1-0 \
    libsdl2-2.0-0 \
    libslirp0 \
    libusb-1.0-0-dev \
    make \
    ninja-build \
    python3 \
    python3-venv \
    python3-crcmod \
    ruby \
    sudo \
    unzip \
    usbutils \
    wget \
    zip \
    build-essential nasm pkg-config yasm \
    file  \
    desktop-file-utils fakeroot \
    fuse  patchelf python3-pip python3-setuptools squashfs-tools strace \
    util-linux zsync libfuse2t64  \
    zsh neovim \
    autoconf \
    automake \
    autopoint \
    bash \
    g++ \
    g++-multilib \
    gettext \
    intltool \
    libc6-dev-i386 \
    libclang-dev \
    libltdl-dev \
    libgl-dev \
    libpcre2-dev \
    libssl-dev \
    libtool-bin \
    libxml-parser-perl \
    lzip \
    openssl \
    p7zip-full \
    patch \
    perl \
    python3-mako \
    python3-packaging \
    python3-pkg-resources \
    python3-setuptools \
    python3-yaml \
    python-is-python3 \
    sed \
    sqlite3 \
    apt-file \
    xz-utils \
    libgl-dev libgl1-mesa-dev \
    nsis \
    nsis-common \
    nsis-doc \
    nsis-pluginapi 

RUN update-alternatives --install /usr/bin/python python /usr/bin/python3 10 \
  && :
    #libaften-dev \

    #libgdk-pixbuf2.0-dev \
RUN useradd -m mxe && usermod --shell /usr/bin/zsh mxe
RUN chmod a+rwx /opt/
RUN echo 'root:password' | chpasswd 
#
RUN apt-get install -y python3-pefile
#
#
#
#

CMD [ "/bin/bash" ]

###################################
# Setup user env
###################################
USER ${USERNAME}
RUN mkdir ~/.local &&  mkdir ~/.local/bin &&  mkdir ~/.cargo && mkdir ~/.cargo/bin
RUN echo "export PATH=\$PATH:\$HOME/.cargo/bin:\$HOME/.local/bin"  >> ~/.bashrc
#
RUN cat <<EOF > /home/mxe/.zshrc
# History Settings
HISTFILE=~/.zsh_history
HISTSIZE=10000
SAVEHIST=10000
setopt appendhistory
setopt sharehistory

# Completion System
autoload -Uz compinit && compinit

# Prompt
PROMPT='%F{cyan}[%n@docker]%f %F{blue}%~%f %# '

# Aliases
alias ls='ls --color=auto'
alias ll='ls -lah'

EOF
# Split the build in two to avoid timeouts, not sure that helps
RUN cd /opt && git clone https://github.com/mxe/mxe.git && cd mxe \
    && echo "MXE_TARGETS := x86_64-w64-mingw32.shared" > settings.mk \
    && echo "JOBS := 2" >> settings.mk \
    && echo "MXE_SILENT_NO_NETWORK :=" >> settings.mk 

WORKDIR /opt/mxe

COPY fdk-aac.patch /tmp/
RUN patch -p1 --dry-run < /tmp/fdk-aac.patch \
    && patch -p1 < /tmp/fdk-aac.patch || :

RUN export MAKEFLAGS="-j4" && make \
    nasm \
    fdk-aac \
    lame \
    libass \
    libvpx \
    ogg \
    opencore-amr \
    opus \
    sdl3 \
    vorbis \
    x264 \
    x265 \
    xvidcore
#_________________________________________________________________________________
# We voluntarily break it in several steps because it takes hours to build
# The price to pay is layer size, dont care
#_________________________________________________________________________________
RUN export MAKEFLAGS="-j4" && make \
  	qt6-qtbase qt6-qtsvg 
RUN export MAKEFLAGS="-j4" && make \
	qt6-qtimageformats
RUN export MAKEFLAGS="-j4" && make \
 	qt6-qtshadertools 
ENV PATH="/opt/mxe/usr/bin:/usr/local/bin:/opt/mxe/bin:/opt/mxe/usr/x86_64-pc-linux-gnu/qt6/bin/:${PATH}"
# --- install libaom
#COPY ./.devcontainer_mxe64/install-libaom.bash /tmp/

WORKDIR /tmp

COPY install-libaom.bash /tmp/
RUN AOM_TAG="v3.14.1" \
    bash install-libaom.bash /opt/mxe
# -- nvenc
RUN git clone https://github.com/FFmpeg/nv-codec-headers.git && cd nv-codec-headers \
    && git checkout "sdk/11.1" \
    && make install DESTDIR=/opt/mxe/usr/x86_64-w64-mingw32.shared/ PREFIX=/
 #
 # This is the big one it can take more than 2h so disable stuff to make it quicker
 #
RUN set -eux; \
    MK_FILE="$(find /opt/mxe/src -name 'qt6-qtdeclarative.mk' | head -n 1)"; \
    test -n "$MK_FILE"; \
    echo "Patching MXE recipe: $MK_FILE"; \
    sed -i "s|-B '\$(BUILD_DIR)'|-B '\$(BUILD_DIR)' \
    -DQT_BUILD_TESTS=OFF \
    -DQT_BUILD_EXAMPLES=OFF \
    -DQT_BUILD_BENCHMARKS=OFF \
    -DBUILD_TESTING=OFF \
    -DQT_BUILD_TOOLS_WHEN_CROSSCOMPILING=OFF \
    -DQT_FEATURE_qml_debug=OFF \
    -DQT_FEATURE_qml_profiler=OFF \
    -DQT_FEATURE_qml_preview=OFF \
    -DQT_FEATURE_quick_designer=OFF \
    -DQT_FEATURE_quick_particles=OFF \
    -DQT_FEATURE_quick_controls2_imagine=OFF \
    -DQT_FEATURE_quick_controls2_material=OFF \
    -DQT_FEATURE_quick_controls2_universal=OFF \
    -DQT_FEATURE_quick_controls2_fusion=OFF|" \
    ${MK_FILE}

# TO DO MANUALLY RUN export MAKEFLAGS="-j6" && \
  # TO DO MANUALLY make qt6-qtdeclarative 
#
#
#
RUN sed -i 's/-DFEATURE_{clang,linguist,qdoc}=ON/-DFEATURE_clang=OFF -DFEATURE_linguist=ON -DFEATURE_qdoc=OFF/' \
    /opt/mxe/src/qt/qt6/qt6-qttools.mk
# That one fails easily
# Disable doc so clang is not neeeded
# TO DO MANUALLY RUN cat /opt/mxe/src/qt6-qttools.mk 2>/dev/null || cat /opt/mxe/src/qt/qt6/qt6-qttools.mk
# TO DO MANUALLY RUN export MAKEFLAGS="-j4" && \
 # TO DO MANUALLY (make qt6-qttools  || (cat /opt/mxe/log/qt6-qttools_x86_64-pc-linux-gnu | tail -n 100 && exit 1)) && echo Done
#  qt6-qttools && echo Done
RUN export MAKEFLAGS="-j4" && cd /opt/mxe && make \
  qt6-qttools qt6-qtdeclarative 

ENV PATH="/opt/mxe/usr/bin:/usr/local/bin:/opt/mxe/bin:/opt/mxe/usr/x86_64-pc-linux-gnu/qt6/bin/:${PATH}"

