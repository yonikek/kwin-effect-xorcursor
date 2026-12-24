{ lib
, stdenv
, cmake
, extra-cmake-modules
, kwin
, wrapQtAppsHook
, qttools
, qtbase
, glslang
}:

stdenv.mkDerivation rec {
  pname = "kwin-effect-xorcursor";
  version = "1.0";

  src = ./.;

  nativeBuildInputs = [
    cmake
    extra-cmake-modules
    wrapQtAppsHook
  ];

  buildInputs = [
    kwin
    qttools
  ];

  # Run the tests as part of every build. The render test skips itself in the
  # sandbox, which has no OpenGL.
  doCheck = true;
  nativeCheckInputs = [
    glslang
  ];
  preCheck = ''
    export QT_PLUGIN_PATH=${qtbase}/${qtbase.qtPluginPrefix}
  '';

  meta = with lib; {
    description = "XOR cursor effect for KDE Plasma";
    license = licenses.gpl2;
    homepage = "https://github.com/yonikek/kwin-effect-xorcursor";
  };
}
