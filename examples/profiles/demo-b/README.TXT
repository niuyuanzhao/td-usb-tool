TDPROFILE demo B - non-executing configuration example
=====================================================

This directory contains only README.TXT and PROFILE.JSON. The JSON is sample
configuration data, not an installer answer file or an executable. Its profile
identifier is fictional, not a machine identifier. No credentials, disk targets,
real machine identifiers, or executable actions are included.

From the project root, create a host-only package with:
  python3 -B tools/pack_profile.py examples/profiles/demo-b --id demo-b --name "Demo B" --size 131072 --output build.nosync/profile-packages/demo-b

The package contains config.img and its checksum manifest profile.json.
Packaging does not access USB, install anything, or copy anything to a TF card.
The image is a deterministic 128 KiB read-only FAT12 volume. Repeat packaging
with identical inputs leaves the package unchanged; conflicting output refuses.
