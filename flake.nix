{
  description = "Native Linux music player for local libraries";

  inputs.nixpkgs.url = "https://channels.nixos.org/nixpkgs-unstable/nixexprs.tar.zst";

  outputs =
    { self, nixpkgs }:
    let
      forAll =
        make:
        nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ] (
          system: make nixpkgs.legacyPackages.${system}
        );
      year = builtins.substring 0 4 self.lastModifiedDate;
      number = at: toString (nixpkgs.lib.toIntBase10 (builtins.substring at 2 self.lastModifiedDate));
      version = "${year}.${number 4}.${number 6}a0+g${self.shortRev or self.dirtyShortRev or "unknown"}";
    in
    {
      packages = forAll (pkgs: {
        default = pkgs.callPackage ./packaging/nix/package.nix { inherit version; };
      });
      devShells = forAll (pkgs: {
        default = pkgs.mkShell.override { stdenv = pkgs.gcc16Stdenv; } {
          inputsFrom = [ self.packages.${pkgs.stdenv.hostPlatform.system}.default ];
          packages = [ pkgs.ccache pkgs.mold ];
        };
      });
    };
}
