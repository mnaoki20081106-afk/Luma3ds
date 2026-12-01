# Luma3DS（個人用改造版）

[boot.firm_Customize-Model](https://github.com/Elves-263/boot.firm_Customize-Model) v1.5（Luma3DS v13.5 / v9.1 ベース）をもとにした改造版です。
ライセンスは上流と同じ GPLv3（`Luma3DS_new/LICENSE`）。

## 元からの変更
- 更新機能（更新アプリ・起動時の新しい版の確認・BearSSL）を削除

## ビルド
GitHub Actions（`.github/workflows/build.yml`）で push のたびにビルドし、`luma-sd` という Artifact に SD カードと同じ並びで置きます。

| ファイル | 置き場所 |
|---|---|
| `boot.firm` | SD:/boot.firm |
| `3ds/luma/new/boot.firm` | バージョン切り替え（v13.5）用 |
| `3ds/luma/9.1/boot.firm` | バージョン切り替え（v9.1）用 |

手元では devkitARM・makerom・firmtool・armips を入れて `bash build.sh` でビルドできます。
