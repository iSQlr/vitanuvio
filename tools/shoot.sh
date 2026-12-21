#!/bin/sh
# Desktop screenshots of the real app (needs a desktop build: see CMakeLists.txt).
#   tools/shoot.sh <build dir> <out dir>
set -e
BIN="$1/vitanuvio"; OUT="$2"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ASSETS="$(cd "$ROOT/deps/astro" && pwd)"
RUN="$OUT/run"; rm -rf "$RUN"; mkdir -p "$RUN/vn-data"
# Cinemeta for catalogs, two local fixture stream add-ons, OpenSubtitles for subtitles
python3 "$ROOT/tools/fake_addon.py" 8765 & FAKE=$!
trap 'kill $FAKE 2>/dev/null' EXIT
printf '%s\n' https://v3-cinemeta.strem.io/manifest.json http://127.0.0.1:8765/alpha/manifest.json \
  http://127.0.0.1:8765/beta/manifest.json https://opensubtitles-v3.strem.io/manifest.json > "$RUN/vn-data/addons.txt"
# a sample Nuvio collection, pinned to the top of Home
cat > "$RUN/vn-data/collections.json" <<'JSON'
{"dirty":false,"collections":[{"id":"sample-1","title":"Weekend Picks","pinToTop":true,"viewMode":"TABBED_GRID","showAllTab":true,"folders":[
 {"id":"f1","title":"Popular Movies","coverImageUrl":"https://images.metahub.space/background/medium/tt1375666/img","tileShape":"LANDSCAPE","hideTitle":false,"catalogSources":[{"addonId":"com.linvo.cinemeta","type":"movie","catalogId":"top"}]},
 {"id":"f2","title":"Top Rated Series","coverImageUrl":"https://images.metahub.space/background/medium/tt0903747/img","tileShape":"LANDSCAPE","hideTitle":false,"catalogSources":[{"addonId":"com.linvo.cinemeta","type":"series","catalogId":"imdbRating"}]},
 {"id":"f3","title":"Movie Night","coverImageUrl":"https://images.metahub.space/background/medium/tt0111161/img","tileShape":"LANDSCAPE","hideTitle":false,"catalogSources":[{"addonId":"com.linvo.cinemeta","type":"movie","catalogId":"imdbRating"},{"addonId":"com.linvo.cinemeta","type":"movie","catalogId":"top"}]},
 {"id":"f4","title":"Something for everyone","coverImageUrl":"https://images.metahub.space/background/medium/tt0944947/img","tileShape":"LANDSCAPE","hideTitle":false,"catalogSources":[{"addonId":"com.linvo.cinemeta","type":"movie","catalogId":"top"},{"addonId":"com.linvo.cinemeta","type":"series","catalogId":"top"}]}]}]}
JSON
# the About page's download count, as the app would have cached it (GitHub rate-limits anonymous calls)
DL=$(gh api "repos/iSQlr/vitanuvio/releases?per_page=100" --jq '[.[].assets[].download_count] | add // 0' 2>/dev/null || echo 0)
TAG=$(gh api "repos/iSQlr/vitanuvio/releases?per_page=1" --jq '.[0].tag_name' 2>/dev/null || echo "")
printf '{"about.downloads":"%s","about.latest":"%s"}\n' "$DL" "$TAG" > "$RUN/vn-data/settings.json"
shot() {   # name, env...
  name="$1"; shift
  ( cd "$RUN" && env ASTRO_SHOT=1 VN_NO_UPDATE_CHECK=1 ASTRO_ASSETS="$ASSETS" VN_ICON="$ROOT/sce_sys/icon0.png" "$@" perl -e 'alarm 90; exec @ARGV' "$BIN" ) | sed "s/^/[$name] /"
}
# Home: the pinned collection, then the catalog rows; save four titles to My List; open one
shot home VN_SHOTS="700:../01_home.png 760:../02_home_rows.png 1100:../03_details_movie.png" \
  VN_KEYS="710:down 770:square 774:right 778:square 782:right 786:square 790:right 794:square 800:confirm"
shot folder VN_SHOTS="1000:../04_collection_folder.png" VN_KEYS="700:confirm"
# a series (rows: collection, My List, Popular movies, Popular series)
shot series VN_SHOTS="1250:../05_details_series.png 1400:../06_details_episodes.png 1600:../07_streams.png" \
  VN_KEYS="700:down 730:down 760:down 830:right 900:confirm 1260:down 1290:right 1300:right 1450:confirm"
# Search tab: Discover, the genre picker, a filtered catalog, then the grid
shot discover VN_TAB=1 VN_SHOTS="700:../08_discover.png 760:../09_discover_genre.png 1100:../10_discover_filtered.png 1160:../11_discover_grid.png" \
  VN_KEYS="710:down 720:right 730:right 740:confirm 770:down 780:down 790:down 800:confirm 1110:down"
shot search VN_TAB=1 VN_TEXT="star wars" VN_SHOTS="700:../12_search_results.png" VN_KEYS="100:confirm 400:down"
shot library VN_TAB=2 VN_SHOTS="400:../13_library.png 500:../13b_library_movies.png 600:../13c_library_sort.png" VN_KEYS="420:right 425:confirm 530:right 535:right 540:right 545:confirm"
# Settings and its pages
shot settings VN_TAB=3 VN_SHOTS="200:../14_settings.png"
shot account VN_TAB=3 VN_SHOTS="300:../15_settings_account.png" VN_KEYS="210:confirm"
shot addons VN_TAB=3 VN_SHOTS="300:../16_settings_addons.png" VN_KEYS="210:down 220:confirm"
shot colls VN_TAB=3 VN_SHOTS="300:../17_settings_collections.png 420:../18_settings_collection.png 600:../19_settings_folder.png" \
  VN_KEYS="210:down 215:down 220:confirm 310:down 320:confirm 430:down 435:down 440:down 445:down 450:confirm"
shot home_rows VN_TAB=3 VN_SHOTS="400:../20_settings_home.png" VN_KEYS="210:down 215:down 220:down 225:confirm"
shot player_set VN_TAB=3 VN_SHOTS="300:../21_settings_player.png" VN_KEYS="210:down 215:down 220:down 225:down 230:confirm"
shot look VN_TAB=3 VN_SHOTS="300:../22_settings_appearance.png" VN_KEYS="210:down 215:down 220:down 225:down 230:down 235:confirm"
shot updates VN_TAB=3 VN_SHOTS="700:../27_settings_updates.png" VN_KEYS="210:down 215:down 220:down 225:down 230:down 235:down 240:confirm"
shot donate VN_TAB=3 VN_SHOTS="300:../28_settings_support.png" VN_KEYS="210:down 215:down 220:down 225:down 230:down 235:down 240:down 245:confirm"
shot about VN_TAB=3 VN_SHOTS="700:../23_settings_about.png" VN_KEYS="210:down 215:down 220:down 225:down 230:down 235:down 240:down 245:down 250:confirm"
# Player: controls, then the right stick (volume, brightness)
shot player VN_DEMO_PLAYER=1 VN_PLAYER_AT=1500 VN_PLAYER_PAUSED=1 \
  VN_SHOTS="200:../24_player.png 260:../25_player_volume.png 360:../26_player_brightness.png" \
  VN_KEYS="210:rup 220:rup 230:rup 240:rup 300:rleft 310:rleft 320:rleft 330:rleft 340:rleft"
# Stream quality limited to 480p (Settings > Player > Stream quality)
python3 - "$RUN/vn-data/settings.json" <<'PY'
import json, sys
p = sys.argv[1]; d = json.load(open(p)); d["player.maxq"] = "480"; json.dump(d, open(p, "w"))
PY
shot lowq VN_SHOTS="1600:../29_streams_480p.png" \
  VN_KEYS="700:down 730:down 760:down 830:right 900:confirm 1260:down 1290:right 1300:right 1450:confirm"
# Home type tabs (All / Movies / Series), then each Home layout (Settings > Home screen > Layout)
python3 - "$RUN/vn-data/settings.json" <<'PY'
import json, sys
p = sys.argv[1]; d = json.load(open(p)); d.pop("player.maxq", None); json.dump(d, open(p, "w"))
PY
shot types VN_SHOTS="1200:../33_home_series.png" VN_KEYS="1000:triangle 1010:triangle 1100:down 1130:up"
shot layout_pick VN_TAB=3 VN_SHOTS="400:../34_settings_layout.png" VN_KEYS="210:down 215:down 220:down 225:confirm 320:confirm"
for L in 1:35_layout_showcase 2:36_layout_wide 3:37_layout_compact 4:38_layout_wall; do
  python3 - "$RUN/vn-data/settings.json" "${L%%:*}" <<'PY'
import json, sys
p = sys.argv[1]; d = json.load(open(p)); d["home.layout"] = sys.argv[2]; d.pop("home.type", None); json.dump(d, open(p, "w"))
PY
  shot "layout${L%%:*}" VN_SHOTS="700:../${L#*:}.png"
done
# a folder that mixes movies and series, on its Series tab; then the profile switcher (demo profiles, no sign-in)
shot folder_tabs VN_SHOTS="1500:../39_folder_series.png" VN_KEYS="700:right 710:right 720:right 1200:confirm 1420:up 1440:right 1450:right 1480:down"
shot profiles VN_DEMO_PROFILES="Israel:#7C5CFF,Kids:#2EA043,Thandi:#D29922" VN_SHOTS="760:../40_switch_profile.png" VN_KEYS="720:start"
