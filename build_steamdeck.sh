#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Steam Deck (SteamOS) build in one step: ./build_steamdeck.sh /path/to/disc2.iso
# SteamOS has no compiler, so this builds inside an Ubuntu 24.04 distrobox that
# shares your home folder, installing distrobox and the build packages first.
# The finished checkout runs on SteamOS itself (./launcher.sh or ./run_game.sh).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CONTAINER="doa2u-build"
DISTROBOX_VERSION="1.8.2.5"
DISTROBOX_SHA256="0c3bc4785ee3be3b89f93abb7cc0a9f60e56989e81319af140a4b60403b18f80"

if [[ "${1:-}" == "--inside" ]]; then
    shift
    cd "${ROOT}"
    # Skip apt-get update/install on rebuilds once every package install_deps.sh needs is present.
    pkgs=()
    seen_install=0
    for token in $(./install_deps.sh --print); do
        if [[ "${seen_install}" -eq 0 ]]; then
            [[ "${token}" == "install" ]] && seen_install=1
            continue
        fi
        [[ "${token}" == -* ]] && continue
        pkgs+=("${token}")
    done
    arch="$(dpkg --print-architecture)"
    if [[ "${#pkgs[@]}" -eq 0 ]] || ! dpkg-query -W -f='${Package}\t${Architecture}\t${Status}\n' "${pkgs[@]}" 2>/dev/null | awk -F'\t' -v arch="${arch}" -v expected="${#pkgs[@]}" '
        ($2 == arch || $2 == "all") && $3 == "install ok installed" && !seen[$1]++ { count++ }
        END { exit (count != expected) }
    '; then
        sudo apt-get update
        ./install_deps.sh
    fi
    exec ./build_game.sh "$@"
fi

# run_game.py passes --update alone to rebuild from private/play-disc after an update.
if [[ "$#" -eq 0 ]]; then
    echo "Usage: ./build_steamdeck.sh /path/to/disc2.iso" >&2
    exit 1
fi
# The container shares only the home folder, so the checkout has to live there.
if [[ "${ROOT}" != "${HOME}"/* ]]; then
    echo "Move this folder under ${HOME} first; the build container shares only your home folder." >&2
    exit 1
fi

export PATH="${HOME}/.local/bin:${PATH}"
if ! command -v distrobox >/dev/null 2>&1; then
    echo "Installing distrobox ${DISTROBOX_VERSION} into ~/.local"
    command -v podman >/dev/null 2>&1 || { echo "SteamOS should include podman; it was not found." >&2; exit 1; }
    tmp="$(mktemp -d)"
    trap 'rm -rf "${tmp}"' EXIT
    curl -fL -o "${tmp}/distrobox.tar.gz" \
        "https://github.com/89luca89/distrobox/archive/refs/tags/${DISTROBOX_VERSION}.tar.gz"
    echo "${DISTROBOX_SHA256}  ${tmp}/distrobox.tar.gz" | sha256sum -c -
    tar xzf "${tmp}/distrobox.tar.gz" -C "${tmp}"
    "${tmp}/distrobox-${DISTROBOX_VERSION}/install" --prefix "${HOME}/.local"
fi

if ! distrobox list | grep -q "[| ]${CONTAINER} "; then
    distrobox create --yes --name "${CONTAINER}" --image ubuntu:24.04
fi
# An ISO outside the home folder is not visible in the container.
exec distrobox enter "${CONTAINER}" -- "${ROOT}/build_steamdeck.sh" --inside "$@"
