#!/bin/sh
# Adds the navidrome plugin to a checkout (your fork) of harmony-ng-plugins:
# copies the folder and adds it to build_plugins.sh (MIPS build + packaging) and to
# scripts/run_host_tests.sh (the test against a fake Navidrome and Yamaha).
# Usage: sh add-to-plugins-repo.sh /path/to/harmony-ng-plugins
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=${1:?usage: add-to-plugins-repo.sh /path/to/harmony-ng-plugins}
[ -f "$REPO/build_plugins.sh" ] || { echo "no build_plugins.sh in $REPO" >&2; exit 1; }

rm -rf "$REPO/navidrome"
mkdir -p "$REPO/navidrome/web"
cp "$HERE/navidrome/manifest.json" "$HERE/navidrome/navidrome.c" "$HERE/navidrome/navidrome_page.h" \
   "$HERE/navidrome/gen_page.py" "$HERE/navidrome/test_fake_navidrome.py" "$HERE/navidrome/README.md" "$REPO/navidrome/"
cp "$HERE/navidrome/web/index.html" "$REPO/navidrome/web/"

python3 - "$REPO" <<'EOF'
import sys
repo = sys.argv[1]

def patch(path, edits):
    s = open(path, encoding='utf-8').read()
    for old, new in edits:
        if new in s:
            continue  # added before
        if old not in s:
            sys.exit('%s: cannot find %r (the script changed: add navidrome by hand)' % (path, old))
        s = s.replace(old, new, 1)
    open(path, 'w', encoding='utf-8').write(s)

patch(repo + '/build_plugins.sh', [
    ('build_c lg-webos lg_webos.c lg_webos "$BEARSSL_LINK"\n',
     'build_c lg-webos lg_webos.c lg_webos "$BEARSSL_LINK"\nbuild_c navidrome navidrome.c navidrome "$BEARSSL_LINK"\n'),
    ('lg-webos/bin/lg_webos android-tv/bin/android_tv; do',
     'lg-webos/bin/lg_webos android-tv/bin/android_tv navidrome/bin/navidrome; do'),
    ('sony-bravia samsung-tv lg-webos android-tv; do',
     'sony-bravia samsung-tv lg-webos android-tv navidrome; do'),
])
patch(repo + '/scripts/run_host_tests.sh', [
    ('build_tv template my_plugin.c test_my_plugin.py\n',
     'build_tv template my_plugin.c test_my_plugin.py\nbuild_tv navidrome navidrome.c test_fake_navidrome.py -DYAMAHA_PORT=18082\n'),
])
print('build_plugins.sh and scripts/run_host_tests.sh: navidrome added')
EOF
echo "navidrome copied to $REPO/navidrome"
