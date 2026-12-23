#!/bin/sh
# SPDX-License-Identifier: MIT
# Fetches the pinned sources in deps.lock into third_party/. libcurl is only needed for its headers:
# the library itself is loaded at run time (libcurl.so.4 is on webOS and every Linux desktop).
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/third_party"
# The WebView's fonts: Liberation 2.1.5 (SIL Open Font License 1.1), the widths of Arial, Times and Courier.
fonts="$root/third_party/liberation"
if [ ! -f "$fonts/LICENSE-liberation.txt" ]; then
    tmp=$(mktemp -d)
    curl -fsSL -o "$tmp/fonts.tar.gz" https://github.com/liberationfonts/liberation-fonts/files/7261482/liberation-fonts-ttf-2.1.5.tar.gz
    echo "7191c669bf38899f73a2094ed00f7b800553364f90e2637010a69c0e268f25d0  $tmp/fonts.tar.gz" | sha256sum -c --quiet -
    tar -xzf "$tmp/fonts.tar.gz" -C "$tmp"
    mkdir -p "$fonts"
    mv "$tmp"/liberation-fonts-ttf-2.1.5/*.ttf "$fonts/"
    mv "$tmp/liberation-fonts-ttf-2.1.5/LICENSE" "$fonts/LICENSE-liberation.txt"
    rm -rf "$tmp"
fi
grep -v '^#' "$root/deps.lock" | while read -r name url commit tag; do
    [ -n "$name" ] || continue
    dest="$root/third_party/$name"
    if [ "$name" = curl ]; then
        [ -f "$dest/include/curl/curl.h" ] && continue
        tmp=$(mktemp -d)
        git -c advice.detachedHead=false clone -q --depth 1 --branch "$commit" "$url" "$tmp/curl"
        mkdir -p "$dest"
        cp -r "$tmp/curl/include" "$dest/" && cp "$tmp/curl/COPYING" "$dest/"
        rm -rf "$tmp"
        continue
    fi
    if [ ! -d "$dest/.git" ]; then
        git clone -q "$url" "$dest"
    fi
    git -C "$dest" fetch -q origin "$commit" 2>/dev/null || git -C "$dest" fetch -q --tags origin
    git -C "$dest" -c advice.detachedHead=false checkout -q "$commit"
    # Local changes to the pinned source, in order (patches/<name>/*.patch); one already applied is kept.
    # A stamp names the series last applied whole: later patches may change an earlier one's lines, so
    # that one alone no longer reverses.
    stamp="$dest/.git/lwv-patches"
    series=$(cat "$root/patches/$name"/*.patch 2>/dev/null | sha256sum | cut -d' ' -f1)
    if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$commit $series" ]; then
        echo "$name at $tag ($commit)"
        continue
    fi
    # Another series was applied: from the pinned source again (what was there stays in git's stash).
    if [ -f "$stamp" ] && ! git -C "$dest" diff --quiet; then
        git -C "$dest" -c user.name=lwv -c user.email=lwv@localhost stash push -q -u -m "before patches $series"
    fi
    for patch in "$root/patches/$name"/*.patch; do
        [ -f "$patch" ] || continue
        if git -C "$dest" apply --reverse --check "$patch" 2>/dev/null; then
            continue
        fi
        git -C "$dest" apply "$patch"
        echo "  patched: $(basename "$patch")"
    done
    echo "$commit $series" > "$stamp"
    echo "$name at $tag ($commit)"
done
