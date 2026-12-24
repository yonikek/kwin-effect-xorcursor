{
  description = "XOR cursor effect for KDE Plasma";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, ... }@inputs: inputs.utils.lib.eachSystem [
    "x86_64-linux" "aarch64-linux"
  ] (system: let
    pkgs = import nixpkgs {
      inherit system;
    };
  in rec {
    packages.default = pkgs.kdePackages.callPackage ./package.nix { };

    # `nix flake check` builds the effect against this flake's KWin and runs the tests.
    checks.default = packages.default;

    devShells.default = pkgs.mkShell {
      inputsFrom = [ packages.default ];
    };
  });
}
