# Maintainer: Your Name <you@example.com>
pkgname=ai-router-git
pkgver=0.1.0
pkgrel=1
pkgdesc="Load, temperature, and hardware aware router for OpenAI, Anthropic, and Ollama APIs"
arch=('x86_64')
url="https://github.com/moegago/Vibe-AI-Router"
license=('custom') # update to match the repo's actual license
depends=('gcc-libs' 'glibc' 'python' 'openssh')
makedepends=('cmake' 'gcc' 'git')
source=("git+$url.git")
sha256sums=('SKIP')
backup=('etc/ai-router/config.json')

pkgver() {
    cd "$srcdir/Vibe-AI-Router"
    printf "r%s.%s" "$(git rev-list --count HEAD)" "$(git rev-parse --short=7 HEAD)"
}

build() {
    cmake -S "$srcdir/Vibe-AI-Router" -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
    cmake --build build
}

package() {
    local repo="$srcdir/Vibe-AI-Router"

    install -Dm755 "$srcdir/build/ai-router" "$pkgdir/usr/lib/ai-router/ai-router"
    install -Dm644 "$repo/config.json" "$pkgdir/etc/ai-router/config.json"

    install -d "$pkgdir/usr/share/ai-router/webui"
    cp -r "$repo/webui/." "$pkgdir/usr/share/ai-router/webui/"

    install -Dm755 /dev/stdin "$pkgdir/usr/bin/ai-router-stack" <<'EOF'
#!/bin/sh
set -e
CFG="${AI_ROUTER_CONFIG:-/etc/ai-router/config.json}"
/usr/lib/ai-router/ai-router --config "$CFG" &
ROUTER=$!
trap 'kill $ROUTER 2>/dev/null' EXIT INT TERM
exec python3 /usr/share/ai-router/webui/server.py --config "$CFG"
EOF
}