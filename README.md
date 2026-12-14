# temperature_logger

複数の鳥かごの温度を多点で測って記録する、自宅用の DIY 装置です。
M5Stack と小型の温度センサで、かごごとの温度を画面に出し、終日の記録を残します。

## いまの状態

- `prototype/core2-tmp118/`: 動いている試作。Core2 + TMP118 で 1 点の温度を画面に出し、microSD に 1 分ごとに記録する。
  使い方は [prototype/core2-tmp118/README.md](prototype/core2-tmp118/README.md)。

  ![試作の 12 時間グラフ](prototype/core2-tmp118/img/12h.png)

- 本番（CoreS3 SE + SHT40 × 5 点 + 手組みの I2C ハブ）: 仕様書は [SPEC.md](SPEC.md)、部品表は [ITEMS.csv](ITEMS.csv)、図は [docs/](docs/)。

## ライセンス

- プログラム（`prototype/`、`tools/`、ファームウェア）: MIT。[LICENSE](LICENSE)
- 文書・図・部品表・イラスト（`SPEC.*`、`docs/`、`ITEMS.csv`）:
  [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/deed.ja)
- 例外: `docs/ref/ada2717.jpg` は Adafruit Industries の写真で、[CC BY-SA 3.0](https://creativecommons.org/licenses/by-sa/3.0/deed.ja)。
  出典は [Adafruit-TCA9548A-I2C-Multiplexer-PCB](https://github.com/adafruit/Adafruit-TCA9548A-I2C-Multiplexer-PCB)。
- 画像生成 AI で作ったイラストは、追加するときに生成サービスの規約を確かめ、ファイルごとに条件を書く。
