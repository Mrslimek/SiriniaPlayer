{
  description = "SiriniaPlayer: a native Linux music player for MPD, built with Noctalia UI. No GTK, no Qt — just Wayland and OpenGL.";
  inputs = {
    nixpkgs.url = "https://channels.nixos.org/nixos-unstable/nixexprs.tar.zst";
  };
  outputs = {self, nixpkgs}:
    let
      lib = nixpkgs.lib;
      systems = ["x86_64-linux" "aarch64-linux"];
      forAllSystems = lib.genAttrs systems;
      # Single source of truth: the project version in meson.build.
      mesonVersion = let
        lines = lib.splitString "\n" (builtins.readFile ./meson.build);
        versionLine = lib.head (builtins.filter (l: lib.hasPrefix "  version:" l) lines);
      in
        lib.elemAt (lib.splitString "'" versionLine) 1;
    in {
      packages = forAllSystems (system: let
        pkgs = import nixpkgs {inherit system;};
        # nixpkgs (unstable and 26.05) still ships libmpdclient 2.24, which
        # lacks mpd_song_get_real_uri (added in 2.25); drop once nixpkgs >= 2.25.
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
        default = pkgs.stdenv.mkDerivation {
          pname = "SiriniaPlayer";
          version = mesonVersion;
          src = ./.;
          nativeBuildInputs = with pkgs; [meson ninja pkg-config wayland-scanner wayland-protocols];
          buildInputs = with pkgs; [libmpdclientNew curl nlohmann_json taglib glib gdk-pixbuf cairo pango harfbuzz freetype fontconfig libwebp libjxl librsvg libglycin libglvnd libepoxy mesa wayland libxkbcommon stb];
        };
      });
    };
}
