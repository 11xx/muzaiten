{
  lib,
  gcc16Stdenv,
  cmake,
  ninja,
  pkg-config,
  python3,
  makeWrapper,
  gst_all_1,
  ffmpeg,
  taglib,
  chromaprint,
  sdl3,
  freetype,
  harfbuzz,
  fontconfig,
  vulkan-headers,
  vulkan-loader,
  libpng,
  libjpeg,
  libjxl,
  libwebp,
  libtiff,
  giflib,
  sqlite,
  glib,
  systemd,
  libsecret,
  libsodium,
  curl,
  dbus,
  wayland,
  utf8proc,
  zlib,
  zstd,
  json_c,
  pipewire,
  version ? "0.0.0+unknown",
}:

gcc16Stdenv.mkDerivation {
  pname = "muzaiten";
  inherit version;
  src = lib.cleanSource ../..;

  nativeBuildInputs = [ cmake ninja pkg-config python3 makeWrapper ];
  buildInputs = [
    gst_all_1.gstreamer
    gst_all_1.gst-plugins-base
    gst_all_1.gst-plugins-good
    gst_all_1.gst-plugins-bad
    gst_all_1.gst-libav
    ffmpeg
    taglib
    chromaprint
    sdl3
    freetype
    harfbuzz
    fontconfig
    vulkan-headers
    libpng
    libjpeg
    libjxl
    libwebp
    libtiff
    giflib
    sqlite
    glib
    systemd
    libsecret
    libsodium
    curl
    utf8proc
    zlib
    zstd
    json_c
    pipewire
  ];

  cmakeBuildType = "Release";
  cmakeFlags = [
    (lib.cmakeBool "BUILD_TESTING" false)
    (lib.cmakeBool "CMAKE_INTERPROCEDURAL_OPTIMIZATION" true)
    (lib.cmakeBool "MUZAITEN_UMBER_DEV_TOOLS" false)
    (lib.cmakeFeature "MUZAITEN_PACKAGE_VERSION" version)
    # The launcher's runtime link is relative to the prefix.
    (lib.cmakeFeature "CMAKE_INSTALL_BINDIR" "bin")
    (lib.cmakeFeature "CMAKE_INSTALL_LIBEXECDIR" "libexec")
  ];
  # A warning that depends on this toolchain must not stop a package.
  env.NIX_CFLAGS_COMPILE = "-Wno-error";

  # Loaded by name when the program first needs them.
  runtimeLibraries = lib.makeLibraryPath [
    chromaprint
    dbus.lib
    libjxl
    vulkan-loader
    wayland
  ];
  postInstall = ''
    wrapProgram $out/bin/muzaiten \
      --prefix GST_PLUGIN_SYSTEM_PATH_1_0 : "$GST_PLUGIN_SYSTEM_PATH_1_0" \
      --suffix PATH : ${lib.makeBinPath [ ffmpeg ]}
    patchShebangs $out/bin/muzaiten-import
  '';

  postFixup = ''
    patchelf --add-rpath "$runtimeLibraries" \
      $out/bin/.muzaiten-wrapped $out/libexec/muzaiten/muzaiten-umber
  '';

  meta = {
    description = "Native music player for local libraries, with ratings and scrobbling";
    homepage = "https://github.com/11xx/muzaiten";
    license = with lib.licenses; [ unlicense unicode-30 asl20 ];
    mainProgram = "muzaiten";
    platforms = lib.platforms.linux;
  };
}
