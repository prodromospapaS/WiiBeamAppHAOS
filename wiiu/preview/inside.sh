# Runs inside the preview container, started by run.sh.
set -e
export PYTHONPATH=/opt/server:/src/wiibeam/tests PREVIEW_BASE=/tmp/base PREVIEW_OUT=/out
export PREVIEW_FONT=/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc
export SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=1
mkdir -p /vol/content /tmp/run/fs:/vol/external01
cp /src/wiiu/content/cacert.pem /vol/content/
cd /tmp/run
g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Wno-missing-field-initializers \
  -Dmbedtls_sha256_starts_ret=mbedtls_sha256_starts -Dmbedtls_sha256_update_ret=mbedtls_sha256_update \
  -Dmbedtls_sha256_finish_ret=mbedtls_sha256_finish -Dmbedtls_sha1_ret=mbedtls_sha1 -I/src/wiiu/preview \
  /src/wiiu/source/main.cpp /src/wiiu/source/ui.cpp /src/wiiu/source/net.cpp /src/wiiu/source/bench.cpp /src/wiiu/preview/*.cpp \
  $(pkg-config --cflags --libs sdl2 SDL2_ttf SDL2_image libcurl) -lmbedcrypto -o app
python3 /src/wiiu/preview/server.py "$2" "$3" > server.log 2>&1 &
for i in $(seq 50); do grep -q ready server.log && break; sleep 0.2; done
for script in $1; do # one after another, so later ones start with the settings the first one saved
  PREVIEW_SCRIPT=/src/wiiu/preview/$script ASAN_OPTIONS=detect_leaks=0 timeout 240 ./app ||
    { echo "$script failed: $?"; tail -20 server.log; exit 1; }
done
grep -i -A8 traceback server.log || true
echo finished
