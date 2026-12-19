{
  description = "External verification and release tooling for seshpeek";
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/e713fda5ec9fad59317d86214b1ee646a11896ea";
    application.url = "github:Captain0hamu/seshpeek/5e8a0b5fad37184a765ecd613c3bac8202ad9ae1";
    application.inputs.nixpkgs.follows = "nixpkgs";
  };
  outputs = { self, nixpkgs, application }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      perSystem = nixpkgs.lib.genAttrs systems (system:
        let
          pkgs = import nixpkgs {
            inherit system;
            config.allowUnfreePredicate = p: nixpkgs.lib.getName p == "google-chrome";
          };
          native = with pkgs; [ cmake ninja pkg-config ];
          curlWs = pkgs.curl.override { websocketSupport = true; };
          libraries = (with pkgs; [ sqlite lz4 jansson openssl glib libsysprof-capture ]) ++ [ curlWs ];
          python = pkgs.python3.withPackages (p: [ p.pygobject3 p.cryptography p.pillow p.pyte ]);
          tests = native ++ libraries ++ [ python ] ++ (with pkgs; [
            bashInteractive dbus gobject-introspection gnome-keyring zsh fish clang-tools
          ]);
          # Nix drops self.rev when --override-input changes the root lock.
          # Recover identity only if the full source NAR matches the pinned Git tree.
          applicationPin = if builtins.pathExists "${application}/verification.json"
            then builtins.fromJSON (builtins.readFile "${application}/verification.json") else {};
          pinnedRevision = applicationPin.verification_commit or "uncommitted";
          pinnedVerification = builtins.fetchTree {
            type = "github";
            owner = "Captain0hamu";
            repo = "seshpeek";
            rev = pinnedRevision;
          };
          verificationRevision = self.rev or (
            if builtins.match "[0-9a-f]{40}" pinnedRevision != null &&
              self.narHash == pinnedVerification.narHash
            then pinnedRevision
            else "uncommitted");
          verificationSource = pkgs.lib.cleanSourceWith {
            src = self;
            filter = path: type:
              let name = baseNameOf path; in
              !(name == ".git" || name == "__pycache__" || name == ".cache" ||
                name == "outputs" || name == "result" || pkgs.lib.hasPrefix "result-" name ||
                (type == "directory" && pkgs.lib.hasPrefix "build" name));
          };
          applicationLock = builtins.fromJSON (builtins.readFile "${application}/flake.lock");
          verificationLock = builtins.fromJSON (builtins.readFile ./flake.lock);
          expectedNixpkgs = applicationLock.nodes.nixpkgs.locked;
          portable = assert pkgs.lib.assertMsg (
            expectedNixpkgs == verificationLock.nodes.nixpkgs.locked &&
            (nixpkgs.rev or "") == expectedNixpkgs.rev &&
            nixpkgs.narHash == expectedNixpkgs.narHash
          ) "Portable materials require the recorded common nixpkgs lock; nixpkgs overrides are not supported";
          application.packages.${system}.portable.overrideAttrs (old: {
            nativeBuildInputs = (old.nativeBuildInputs or []) ++ [ pkgs.python3 ];
            cmakeFlags = (old.cmakeFlags or []) ++ [
              "-DBSESS_PORTABLE_MATERIALS=ON"
              "-DBSESS_VERIFICATION_DIR=${verificationSource}"
              "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"
            ];
            inherit verificationSource;
            inherit verificationRevision;
            applicationRevision = application.rev or (application.dirtyRev or "uncommitted");
            preConfigure = (old.preConfigure or "") + ''
              if ! grep -q BSESS_VERIFICATION_DIR "$src/CMakeLists.txt"; then
                echo 'Select an application source with the external verification interface; use --override-input application path:/absolute/source' >&2
                exit 1
              fi
            '';
          });
        in {
          packages = {
            default = portable;
            inherit portable;
            native = application.packages.${system}.default;
            portable-linker = application.packages.${system}.portable-linker;
          };
          devShells = {
            default = self.devShells.${system}.tests;
            tests = pkgs.mkShell {
              packages = tests;
              BSESS_TEST_PYTHON = "${python}/bin/python3";
              DEMO_FONT = "${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSansMono.ttf";
            };
            browsers = pkgs.mkShell ({
              packages = tests ++ [ pkgs.firefox pkgs.geckodriver pkgs.nss pkgs.nss.tools pkgs.libsecret ] ++
                pkgs.lib.optionals (system == "x86_64-linux") [ pkgs.google-chrome ];
              BSESS_TEST_PYTHON = "${python}/bin/python3";
              DEMO_FONT = "${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSansMono.ttf";
              BSESS_FIREFOX_BINARY = "${pkgs.firefox}/bin/firefox";
              BSESS_NSS_LIBRARY = "${pkgs.nss}/lib/libnss3.so";
              BSESS_NSS_TOOLS = "${pkgs.nss.tools}/bin";
            } // pkgs.lib.optionalAttrs (system == "x86_64-linux") {
              BSESS_CHROME_BINARY = "${pkgs.google-chrome}/bin/google-chrome-stable";
            });
          };
        });
    in {
      packages = nixpkgs.lib.mapAttrs (_: value: value.packages) perSystem;
      devShells = nixpkgs.lib.mapAttrs (_: value: value.devShells) perSystem;
    };
}
