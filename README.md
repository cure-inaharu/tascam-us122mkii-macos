# TASCAM US-122mkII macOS (Apple Silicon) Driver

[English](#english) | [日本語](#日本語)

---

<a id="english"></a>
## English

An unofficial, open-source, user-space CoreAudio driver for the **TASCAM US-122mkII** (`VID: 0x0644`, `PID: 0x8021`) on **Apple Silicon (`arm64`) macOS**.

Official TASCAM support for the US-122mkII ended at macOS Mojave (10.14) with an Intel-only kernel extension (`kext`). Because the device is not USB Audio Class-compliant, modern Apple Silicon Macs cannot use it natively. This project bridges the device in user space using **IOKit USB** and a native **CoreAudio HAL `AudioServerPlugIn`** — **no kext and no SIP disabling required**.

> [!WARNING]
> **Disclaimer / Use at Your Own Risk**
> - This is an **unofficial** third-party project and is **not affiliated with, endorsed by, or supported by TEAC Corporation / TASCAM**. All product names and trademarks are the property of their respective owners.
> - This software is provided **"AS IS"**, without warranty of any kind (see [LICENSE](LICENSE)). The author is not responsible for any hardware damage, data loss, hearing damage, or system instability resulting from its use.
> - **Protect your ears and speakers:** Always lower your monitor/headphone volume before testing playback or switching sample rates for the first time.

### Features & Status

- **Supported:**
  - 2-channel stereo audio playback & 2-channel audio capture (24-bit `S24_3LE` over USB High-Speed Isochronous)
  - Sample rates: `44.1 kHz`, `48 kHz`, `88.2 kHz`, `96 kHz`
  - Software master output volume & mute control (works with macOS volume keys)
  - USB hot-plugging (auto-reconnect when plugged/unplugged)
  - No kext / works with System Integrity Protection (SIP) enabled
- **Known Limitations:**
  - **MIDI I/O** (`EP 0x83` / `0x04`) is not yet implemented.
  - Built and tested on **Apple Silicon (`arm64`) / macOS 26.7.1**. Intel (`x86_64`) Macs are not tested.
  - Clock synchronization currently uses host-time pacing with drift guard rather than hardware feedback synchronization.

### Architecture

Because `coreaudiod` runs in a sandbox that disallows direct `IOUSBDeviceUserClient` access, this driver uses two user-space components communicating over POSIX shared memory (`shm_open`):

1. **USB Bridge Daemon (`driver/us122mkii_daemon.c`)**
   - Opens the US-122mkII (`0x0644:0x8021`) via IOKit (`IOUSBLib`), selects Interface 1 / Alternate Setting 1, sets the sample rate via UAC endpoint control, and streams 24-bit stereo audio over Isochronous pipes (`0x02` OUT / `0x81` IN).
   - Runs in the background as a user `LaunchAgent`.
2. **CoreAudio HAL Plug-In (`driver/TASCAM_US122mkII_HAL.c`)**
   - Native `arm64` `AudioServerPlugIn` installed to `/Library/Audio/Plug-Ins/HAL/TASCAM_US122mkII.driver`.
   - Exposes `TASCAM US-122mkII` as a standard macOS audio device for System Settings, DAWs, browsers, etc.

### Requirements

- Apple Silicon Mac (`arm64`)
- Xcode or Xcode Command Line Tools (`xcode-select --install`)

### Build & Install

```bash
# 1. Build the HAL plugin and USB daemon
make -C driver

# 2. Install (requires sudo to copy to /Library/Audio/Plug-Ins/HAL and /usr/local/bin, and restart coreaudiod)
./driver/install.sh
```

After installation, select **`TASCAM US-122mkII`** in **System Settings → Sound** or **Audio MIDI Setup**.

### Uninstall

```bash
./driver/uninstall.sh
```

### Troubleshooting

- Check the daemon log:
  ```bash
  cat /tmp/us122mkii_daemon.log
  ```
- Restart the USB daemon manually:
  ```bash
  launchctl kickstart -kp "gui/$(id -u)/com.local.tascam.us122mkii"
  ```
- Restart CoreAudio manually:
  ```bash
  sudo killall coreaudiod
  ```

---

<a id="日本語"></a>
## 日本語

公式サポートが macOS Mojave (10.14) で終了し、Intel (`x86_64`) 用 kext しか存在しない **TASCAM US-122mkII** (`VID: 0x0644`, `PID: 0x8021`) を、**Apple Silicon (`arm64`) の現行 macOS** でネイティブの CoreAudio オーディオインターフェースとして動作させるための非公式ユーザー空間ドライバです。

カーネル拡張（kext）や SIP（システム整合性保護）の無効化は不要です。

> [!WARNING]
> **免責事項（ご利用の前に必ずお読みください）**
> - 本プロジェクトは個人による**非公式**のオープンソース実装であり、**ティアック株式会社（TEAC Corporation / TASCAM）とは一切関係ありません**。記載の製品名・商標は各社の登録商標または商標です。
> - 本ソフトウェアは MIT ライセンスに基づき**現状有姿（AS IS）・無保証**で提供されます（詳細は [LICENSE](LICENSE) を参照）。本ソフトウェアの利用により生じた機器の故障、データ損失、システム不具合、聴覚への影響等について、作者は一切の責任を負いません。自己責任でご利用ください。
> - **聴覚・機器保護のため、初回テストやサンプルレート変更時は必ずヘッドホン・スピーカーの音量を十分に下げた状態で確認してください。**

### 対応機能と制限事項

- **対応済み:**
  - 2ch ステレオ再生・2ch 録音（USB High-Speed Isochronous / 24-bit `S24_3LE`）
  - サンプルレート: `44.1 kHz` / `48 kHz` / `88.2 kHz` / `96 kHz`
  - マスター出力ボリューム・ミュート制御（macOS の音量キーに対応）
  - USB ホットプラグ（抜き差し時の自動再接続）
  - kext 不要・SIP 有効のまま動作
- **既知の制限事項:**
  - **MIDI 入出力**（EP `0x83` / `0x04`）は未実装です。
  - 動作確認環境は **Apple Silicon (`arm64`) / macOS 26.7.1** です。Intel Mac (`x86_64`) では未検証です。
  - バッファのドリフト補正による簡易同期であり、ハードウェアフィードバック同期は未実装です。

### アーキテクチャ

macOS の `coreaudiod` サンドボックスでは `IOUSBDeviceUserClient` への直接アクセスが制限されているため、POSIX 共有メモリ（`shm_open`）を介した 2 コンポーネント構成を採用しています。

1. **USB ブリッジデーモン (`driver/us122mkii_daemon.c`)**
   - IOKit (`IOUSBLib`) で US-122mkII の Interface 1 / Alternate Setting 1 を開き、UAC 制御コマンドでサンプルレート設定後、Isochronous パイプ（`0x02` 出力 / `0x81` 入力）で 24-bit ステレオ音声を送受信します。
   - LaunchAgent としてバックグラウンド常駐します。
2. **CoreAudio HAL プラグイン (`driver/TASCAM_US122mkII_HAL.c`)**
   - `/Library/Audio/Plug-Ins/HAL/TASCAM_US122mkII.driver` に配置される `arm64` ネイティブの `AudioServerPlugIn` です。

### 必要環境

- Apple Silicon 搭載 Mac (`arm64`)
- Xcode または Xcode Command Line Tools (`xcode-select --install`)

### ビルドとインストール

```bash
# 1. ビルド
make -C driver

# 2. インストール（/Library/Audio/Plug-Ins/HAL および /usr/local/bin への配置と coreaudiod 再起動のため sudo が必要です）
./driver/install.sh
```

インストール後、**システム設定 ＞ サウンド** または **Audio MIDI 設定** に **`TASCAM US-122mkII`** が表示されます。

### アンインストール

```bash
./driver/uninstall.sh
```

### ディレクトリ構成

- `driver/us122_shm.h` — ロックフリー共有メモリリングバッファ定義
- `driver/us122mkii_daemon.c` — IOKit USB アイソクロナス送受信デーモン
- `driver/TASCAM_US122mkII_HAL.c` — CoreAudio `AudioServerPlugIn` 実装
- `driver/Info.plist` — HAL プラグインバンドル設定
- `driver/Makefile` — ビルド定義（`arm64` ビルド + ad-hoc コード署名）
- `driver/install.sh` / `driver/uninstall.sh` — 導入・削除スクリプト
- `probe_us122.c` — USB インターフェース・エンドポイント疎通確認用ツール
- `test_stream.c` — 単体での 440Hz サイン波出力＆キャプチャ検証用ツール

### トラブルシューティング

- デーモンの動作ログ確認：
  ```bash
  cat /tmp/us122mkii_daemon.log
  ```
- デーモンを手動で再起動：
  ```bash
  launchctl kickstart -kp "gui/$(id -u)/com.local.tascam.us122mkii"
  ```
- `coreaudiod` を手動で再起動：
  ```bash
  sudo killall coreaudiod
  ```

---

## Credits

USB endpoint mappings and sample-rate control protocol details were informed by the community Linux driver [serifpersia/us144mkii](https://github.com/serifpersia/us144mkii) (`us122mkii` branch).

## License

[MIT License](LICENSE)
