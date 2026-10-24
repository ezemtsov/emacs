{ pkgs ? import <nixpkgs> {} }:

# Development environment for the Wayland (pwayl) and Skia builds of this
# tree: `nix-shell' here, then
#   ./configure --with-pwayl --with-skia --without-native-compilation \
#     --without-imagemagick --without-tree-sitter
# (add --enable-pwayl-skia-test-hooks for the test hooks), make -C src.
# Part of the droppable development tail.

pkgs.mkShell {
  nativeBuildInputs = with pkgs; [
    autoconf
    automake
    clang-tools
    gdb
    pkg-config
    texinfo
    wayland-scanner

    grim
    (python3.withPackages (ps: [ ps.pillow ]))
  ];

  buildInputs = with pkgs; [
    # Skia.
    skia
    fontconfig
    freetype
    harfbuzz
    icu
    libepoxy
    libGL
    libGLU
    libx11
    libxext

    # Native Wayland backend.
    wayland
    wayland-protocols
    libxkbcommon
    libgbm
    libdrm

    # Image formats and compression.
    expat
    giflib
    libjpeg
    libpng
    librsvg
    libtiff
    libwebp
    zlib

    # Emacs build/runtime dependencies.
    gdk-pixbuf
    glib
    gnutls
    gtk3
    jansson
    libxml2
    ncurses
    ncurses.dev
    pango
    sqlite
    tree-sitter
    webkitgtk_4_1
  ];

  shellHook = ''
    export SKIA_DIR="${pkgs.skia}"
    export SKIA_LIBS="-L${pkgs.skia}/lib -lskia"
    export SKIA_CFLAGS="-I${pkgs.skia}/include/skia"

    echo "Emacs Wayland+Skia development environment ready"
  '';
}
