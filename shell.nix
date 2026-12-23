let
  pkgs = import <nixpkgs> { };
  xssWrapper = pkgs.writeTextDir "lib/pkgconfig/xss.pc" ''
    prefix=${pkgs.libXScrnSaver}
    exec_prefix=''${prefix}
    libdir=''${exec_prefix}/lib
    includedir=''${prefix}/include

    Name: Xss
    Description: X11 Screen Saver extension library
    Version: ${pkgs.libXScrnSaver.version}
    Requires: x11 xext
    Cflags: -I''${includedir}
    Libs: -L''${libdir} -lXss
  '';
in pkgs.mkShell.override {
  stdenv = pkgs.llvmPackages_23.libcxxStdenv;
} {
  nativeBuildInputs = [
    pkgs.xmake
    pkgs.cmake
    pkgs.ninja
    pkgs.pkg-config

    pkgs.mold

    pkgs.llvmPackages_23.libcxx
    pkgs.llvmPackages_23.libcxx.dev
    pkgs.llvmPackages_23.compiler-rt
    pkgs.llvmPackages_23.bintools-unwrapped
    (pkgs.llvmPackages_23.clang-tools.override {
      enableLibcxx = true;
     })

    pkgs.python313
    pkgs.python313Packages.pip
    pkgs.python313Packages.setuptools
    pkgs.python313Packages.wheel

    pkgs.meshoptimizer

    pkgs.zenity

    # SDL3
    pkgs.util-macros
    pkgs.vulkan-loader

    pkgs.shader-slang

    pkgs.dotnetCorePackages.sdk_10_0
  ];

  buildInputs = [
    pkgs.util-macros
    pkgs.libX11
    pkgs.libxcb
    pkgs.libXScrnSaver
    pkgs.libXcursor
    pkgs.libXext
    pkgs.libXfixes
    pkgs.libXi
    pkgs.libXrandr
    pkgs.xorgproto

    # NativeAOT links the runtime's compression library against it
    pkgs.brotli
  ];

  PKG_CONFIG_PATH = "${xssWrapper}/lib/pkgconfig:$PKG_CONFIG_PATH";
  DOTNET_ROOT = "${pkgs.dotnetCorePackages.sdk_10_0}/share/dotnet";
  LIBCXX_PATH="${pkgs.llvmPackages_23.libcxx.dev}";
  LD_LIBRARY_PATH="${pkgs.lib.makeLibraryPath [
    pkgs.llvmPackages_23.libcxx
    pkgs.gcc14.cc.lib
    pkgs.vulkan-loader
    pkgs.alsa-lib
    pkgs.libpulseaudio
    pkgs.icu
    # SDL3
    pkgs.libX11
    pkgs.libxcb
    pkgs.libXScrnSaver
    pkgs.libXcursor
    pkgs.libXext
    pkgs.libXfixes
    pkgs.libXi
    pkgs.libXrandr
  ]}";
  NIX_ENFORCE_NO_NATIVE = "0";

  hardeningDisable = [ "all" ];
}
