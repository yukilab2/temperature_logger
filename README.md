# temperature_logger

小鳥のかご 3 つの温度を多点で測って記録する、自宅用の DIY 装置です。
M5Stack と小型の温度センサで、かごごとの温度を画面に出し、終日の記録を残します。

## いまの状態

- `prototype/core2-tmp118/`: 動いている試作。Core2 + TMP118 で 1 点の温度を表示する。
- 本番（CoreS3 SE + SHT40 × 5 点 + 手組みの I2C ハブ）の仕様書・部品表・配線図は、レビューの反映が済んだら追加します。

## ライセンス

- プログラム（`prototype/`、`tools/`、ファームウェア）: MIT。[LICENSE](LICENSE)
- 文書・図・部品表・イラスト（`SPEC.*`、`docs/`、`ITEMS.csv`）:
  [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/deed.ja)
- 例外: `docs/ref/ada2717.jpg` は Adafruit Industries の写真で、[CC BY-SA 3.0](https://creativecommons.org/licenses/by-sa/3.0/deed.ja)。
  出典は [Adafruit-TCA9548A-I2C-Multiplexer-PCB](https://github.com/adafruit/Adafruit-TCA9548A-I2C-Multiplexer-PCB)。
- 画像生成 AI で作ったイラストは、追加するときに生成サービスの規約を確かめ、ファイルごとに条件を書く。
