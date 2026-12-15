# TASCAM US-122mkII macOS (Apple Silicon) Driver

公式サポートが macOS Mojave (10.14) で終了し、Intel (`x86_64`) 用 kext しか存在しない **TASCAM US-122mkII** (`VID: 0x0644`, `PID: 0x8021`) を、**Apple Silicon (`arm64`) の現行 macOS** でネイティブの CoreAudio オーディオインターフェースとして動作させるためのユーザー空間ドライバです。

カーネル拡張（kext）や SIP（システム整合性保護）の無効化は不要です。

## アーキテクチャ

macOS の `coreaudiod` サンドボックス仕様に準拠するため、POSIX 共有メモリ（`shm_open`）を介した 2 コンポーネント構成になっています。

1. **USB ブリッジデーモン (`driver/us122mkii_daemon.c`)**
   - IOKit (`IOUSBLib`) を用いて US-122mkII の Interface 1 / Alternate Setting 1 を直接オープン
   - UAC エンドポイント制御によるサンプルレート切り替え（`44.1 / 48 / 88.2 / 96 kHz`）
   - 24-bit ステレオ (`S24_3LE`) の USB High-Speed Isochronous 双方向ストリーミング（EP `0x02` 再生 / EP `0x81` 録音）
   - LaunchAgent としてバックグラウンド常駐し、USB ホットプラグ（抜き差し自動再接続）に対応
2. **CoreAudio HAL プラグイン (`driver/TASCAM_US122mkII_HAL.c`)**
   - `/Library/Audio/Plug-Ins/HAL/TASCAM_US122mkII.driver` に配置される `arm64` ネイティブ `AudioServerPlugIn`
   - 2ch 入力 / 2ch 出力（32-bit Float）、マスターボリューム・ミュート制御、サンプルレート変更に対応

## ビルドとインストール

Xcode Command Line Tools（または Xcode）が必要です。

```bash
# 1. ビルド
make -C driver

# 2. インストール（HAL プラグイン配置・LaunchAgent 登録・coreaudiod 再起動）
./driver/install.sh
```

インストール後、**システム設定 ＞ サウンド** または **Audio MIDI 設定** に **`TASCAM US-122mkII`** が表示されます。

## アンインストール

```bash
./driver/uninstall.sh
```

## ディレクトリ構成

- `driver/us122_shm.h` — ロックフリー共有メモリリングバッファ定義
- `driver/us122mkii_daemon.c` — IOKit USB アイソクロナス送受信デーモン
- `driver/TASCAM_US122mkII_HAL.c` — CoreAudio `AudioServerPlugIn` 実装
- `driver/Info.plist` — HAL プラグインバンドル設定
- `driver/Makefile` — ビルド定義（`arm64` ビルド + ad-hoc コード署名）
- `driver/install.sh` / `driver/uninstall.sh` — 導入・削除スクリプト
- `probe_us122.c` — USB インターフェース・エンドポイント疎通確認用ツール
- `test_stream.c` — 単体での 440Hz サイン波出力＆キャプチャ検証用ツール

## トラブルシューティング

- デーモンの動作ログは `/tmp/us122mkii_daemon.log` に出力されます。
  ```bash
  cat /tmp/us122mkii_daemon.log
  ```
- デーモンを手動で再起動する場合：
  ```bash
  launchctl kickstart -kp "gui/$(id -u)/com.local.tascam.us122mkii"
  ```
- `coreaudiod` を手動で再起動する場合：
  ```bash
  sudo killall coreaudiod
  ```

## Credits

USB エンドポイントおよびレート設定プロトコルの解析にあたり、[serifpersia/us144mkii](https://github.com/serifpersia/us144mkii) (`us122mkii` ブランチ) を参考にしました。
