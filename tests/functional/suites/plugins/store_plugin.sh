# shellcheck shell=bash

plugin=$(findPlugin libstore_plugin)

nix build --plugin-files "$plugin" --store "mystore://" -f ../../nix-build-examples.nix
