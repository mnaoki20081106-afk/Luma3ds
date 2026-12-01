#!/usr/bin/env bash
# Luma3DS（boot.firm_Customize-Model v1.5 ベース）のビルド。Linux / devkitPro の MSYS2 / GitHub Actions 用。
#
#   bash build.sh          新しい方（v13.5）と v9.1 をビルド
#   bash build.sh new      新しい方だけ
#   bash build.sh v9.1     v9.1 だけ
#   bash build.sh clean    make clean
#
# 必要なもの: devkitARM（DEVKITPRO / DEVKITARM）、git、make、makerom、firmtool、armips（v9.1 のみ）
# 出力: out/sd/ 以下に SD カードと同じ並びで置く
#   out/sd/boot.firm                新しい方（起動用）
#   out/sd/3ds/luma/new/boot.firm   新しい方（バージョン切り替え用）
#   out/sd/3ds/luma/9.1/boot.firm   v9.1（バージョン切り替え用）
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
NEW_DIR="$ROOT/Luma3DS_new"
V91_DIR="$ROOT/Luma3DS_v9_1"
FONT="$ROOT/font_jp/font_jp.bin"
CACHE="$ROOT/.libctru"
OUT="$ROOT/out"

NEW_TAG="$(tr -d ' \r\n' < "$NEW_DIR/UPSTREAM_VERSION")"
if [[ ! $NEW_TAG =~ ^v[0-9]+\.[0-9]+(\.[0-9]+)?$ ]]; then
  echo "!! Luma3DS_new/UPSTREAM_VERSION に上流の版（例: v13.5）を書いてください。" >&2
  exit 1
fi
export LUMA_NEW_TAG="$NEW_TAG" LUMA_NEW_VERSION="${NEW_TAG#v}"
# メニューの上に出す版（ビルドしたコミット）
FORK_BUILD_ID="$(git -C "$ROOT" rev-parse --short=7 HEAD 2>/dev/null || echo dev)"
export FORK_BUILD_ID

# 上流は libctru と Luma3DS のリリースを合わせているので、同じころの libctru を使う
NEW_CTRU="${NEW_CTRU:-v2.7.1}"
V91_CTRU="${V91_CTRU:-v2.2.2}"

MODE="${1:-all}"
case "$MODE" in
  all|new|v9.1|clean) ;;
  *) echo "!! all / new / v9.1 / clean のどれかを指定してください（指定値: $MODE）" >&2; exit 1 ;;
esac

if [ "$MODE" = clean ]; then
  make -C "$NEW_DIR" clean || true
  make -C "$V91_DIR" clean || true
  rm -rf "$OUT"
  exit 0
fi

: "${DEVKITPRO:?DEVKITPRO が設定されていません}"
: "${DEVKITARM:?DEVKITARM が設定されていません}"

case "$ROOT" in
  *[!A-Za-z0-9/._-]*)
    echo "!! パスに空白・括弧・日本語などが入っていると make が失敗します: $ROOT" >&2
    exit 1 ;;
esac

for tool in git make makerom firmtool; do
  command -v "$tool" >/dev/null || { echo "!! $tool が見つかりません" >&2; exit 1; }
done
if [ "$MODE" != new ]; then
  command -v armips >/dev/null || { echo "!! armips が見つかりません（v9.1 に必要）" >&2; exit 1; }
fi

# libctru は版ごとにソースから作って .libctru/<版>/ に置く（2 回目からは使い回す）
libctru() {
  local ver="$1" prefix="$CACHE/$1" src="$CACHE/src-$1"
  [ -f "$prefix/lib/libctru.a" ] && return 0
  rm -rf "$src"
  git clone --quiet --depth 1 --branch "$ver" https://github.com/devkitPro/libctru "$src"
  sed -i 's/-Werror//g' "$src/libctru/Makefile"
  make -C "$src/libctru" -j"$(nproc)"
  rm -rf "$prefix"
  mkdir -p "$prefix"
  cp -a "$src/libctru/include" "$src/libctru/lib" "$prefix/"
  rm -rf "$src"
}

build_version() {
  local label="$1" dir="$2" ver="$3" target="$4" firm="$5"
  echo "=== $label をビルド ==="
  libctru "$ver"
  make -C "$dir" clean || true
  CTRULIB="$CACHE/$ver" STRICT="${STRICT:-0}" GIT_CEILING_DIRECTORIES="$ROOT" make -C "$dir" "$target"
  if [ ! -s "$firm" ]; then
    echo "!! $label: boot.firm が出来ていません ($firm)" >&2
    exit 1
  fi
}

# FIRM の後ろ（0x200 境界）に日本語フォントを付ける
attach_font() {
  local firm="$1" out="$2" size
  mkdir -p "$(dirname "$out")"
  cp "$firm" "$out"
  size=$(stat -c %s "$out")
  truncate -s $(( (size + 0x1FF) & ~0x1FF )) "$out"
  cat "$FONT" >> "$out"
}

rm -rf "$OUT"
mkdir -p "$OUT/sd"

if [ "$MODE" = all ] || [ "$MODE" = new ]; then
  build_version "v$LUMA_NEW_VERSION" "$NEW_DIR" "$NEW_CTRU" all "$NEW_DIR/boot.firm"
  attach_font "$NEW_DIR/boot.firm" "$OUT/sd/3ds/luma/new/boot.firm"
  cp "$OUT/sd/3ds/luma/new/boot.firm" "$OUT/sd/boot.firm"
fi

if [ "$MODE" = all ] || [ "$MODE" = v9.1 ]; then
  build_version "v9.1" "$V91_DIR" "$V91_CTRU" firm "$V91_DIR/out/boot.firm"
  attach_font "$V91_DIR/out/boot.firm" "$OUT/sd/3ds/luma/9.1/boot.firm"
  [ -s "$OUT/sd/boot.firm" ] || cp "$OUT/sd/3ds/luma/9.1/boot.firm" "$OUT/sd/boot.firm"
fi

echo
echo "完了: $OUT/sd/"
find "$OUT/sd" -type f -exec ls -l {} \;
