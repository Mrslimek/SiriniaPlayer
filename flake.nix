{
  description = "SiriniaPlayer A native Linux music player for MPD, built with Noctalia UI. No GTK, no Qt — just Wayland and OpenGL.";
  inputs = {
    nixpkgs.url = "https://channels.nixos.org/nixos-unstable/nixexprs.tar.zst";
  };
  outputs = {
    self,
    nixpkgs,
  }: let
    system = "x86_64-linux";
    pkgs = import nixpkgs {inherit system;};
    libmpdclientNew = pkgs.libmpdclient.overrideAttrs (old: {
      version = "2.25";
      src = pkgs.fetchFromGitHub {
        owner = "MusicPlayerDaemon";
        repo = "libmpdclient";
        tag = "v2.25";
        hash = "sha256-hTjOvev+UpubavuIaAiWhTF8D93wxhDqHSpYuY87OV8=";
      };
    });
  in {
    packages.${system}.default = pkgs.stdenv.mkDerivation {
      pname = "SiriniaPlayer";
      version = "0.0.7";
      src = ./.;
      nativeBuildInputs = with pkgs; [meson ninja pkg-config wayland-scanner wayland-protocols];
      buildInputs = with pkgs; [libmpdclientNew curl nlohmann_json taglib glib gdk-pixbuf cairo pango harfbuzz freetype fontconfig libwebp libjxl librsvg libglycin libglvnd libepoxy mesa wayland libxkbcommon stb];
    };
  };
}
