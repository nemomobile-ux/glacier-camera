#!/bin/bash
# A new home folder for the UI test, with one picture for the link to the last photo.
# Usage: prepare-home.sh HOME
set -e
rm -rf "$1"
mkdir -p "$1/Pictures"
cp "$(dirname "$0")/../../images/glacier-camera.png" "$1/Pictures/camera_test.png"
