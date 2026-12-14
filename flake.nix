{
  description = "Fil-C development environment";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-parts = {
      url = "github:hercules-ci/flake-parts";
      inputs.nixpkgs-lib.follows = "nixpkgs";
    };
  };

  outputs =
    inputs@{ flake-parts, ... }:
    flake-parts.lib.mkFlake { inherit inputs; } {
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];

      perSystem =
        { pkgs, lib, ... }:
        let
          fhsEnv = pkgs.buildFHSEnv {
            pname = "fil-c-dev";
            version = "0.687";
            extraOutputsToInstall = [ "dev" ];
            targetPkgs =
              pkgs: with pkgs; [
                (lib.hiPrio gcc)
                (lib.lowPrio clang)
                lld
                binutils
                glibc.dev
                glibc.static
                linuxHeaders

                gnumake
                cmake
                ninja
                pkg-config
                autoconf
                automake
                libtool
                m4
                bison
                flex
                texinfo
                gettext
                patchelf

                ruby
                python3
                perl

                curl
                openssl
                zlib

                git
                patch
                which
                file
                hostname
                bc
                unzip
                zip
              ];
            runScript = "bash";
          };
        in
        {
          packages.dev-env = fhsEnv;
          devShells.default = fhsEnv.env;
          formatter = pkgs.nixfmt;
        };
    };
}
