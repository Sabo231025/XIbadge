# 电子吧唧固件（ESP32-S3 / ESP-IDF 5.5.5）

## 目标与依赖

- MCU：ESP32-S3，16MB Flash，8MB PSRAM（Quad，40MHz）
- 框架：ESP-IDF v5.5.5，目标 `esp32s3`
- 入口：`main/main.c` 的 `app_main()`

## 构建

```powershell
cd program
idf.py set-target esp32s3
idf.py build
```

## 烧录与监视

```powershell
idf.py -p COM3 flash monitor
```

OTA 已下线（2026-11-04），目前只能 USB 烧录。

## 分区

唯一真源为 `partitions.csv`：

| 分区 | 偏移 | 大小 |
|---|---|---|
| nvs | 0x9000 | 24KB |
| phy_init | 0xF000 | 4KB |
| factory | 0x10000 | 12MB |
| coredump | 0xC10000 | 256KB |

分区表变更需要整片重刷分区表（`idf.py flash` 会自动写 0x8000）；NVS 在 0x9000，正常刷机不会清空 Wi-Fi 配置，只有 `erase-flash` 才会。

## 配置约定

- `sdkconfig.defaults` 是“防 Set Target 重置”的基线：任何手工调参必须同时写入 `sdkconfig` 和 `sdkconfig.defaults`，否则 VS Code 扩展执行 Set Target（fullclean + 重新生成）时会回落 IDF 默认值。
- `sdkconfig.old` 是 Kconfig 自动备份，不入库。
- 崩溃现场落在 coredump 分区（ELF 格式），取回与分析见 `.trae/reviews/firmware-review-2026-11-04.md` 的 P2-36 小节。
