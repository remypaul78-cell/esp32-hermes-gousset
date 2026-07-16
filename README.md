# ESP32 Hermes Gousset — Wearable Voice Assistant

ESP32-S3 AMOLED 1.75" wearable voice assistant with real-time speech-to-text transcription and Hermes AI responses.

## What it does

- **Push-to-talk** — press GPIO0 (BOOT button) to start/stop listening
- **Real-time transcription** — speech streamed via WebSocket to Whisper on VPS, partial results displayed live
- **Hermes AI responses** — final transcription sent to Hermes AI, response displayed on screen
- **AMOLED 1.75"** round display (466x466) with LVGL UI
- **Pigeon Defender integration** — icon on home screen to trigger pigeon deterrent

## Hardware

- Waveshare ESP32-S3-Touch-AMOLED-1.75C (with case)
- ES8311 codec (speaker) + ES7210 codec (microphone)
- AMOLED 466x466 round display
- GPIO0 button (BOOT)

## Architecture

```
GPIO0 press -> start listening -> I2S audio stream -> WebSocket -> VPS Whisper
                                                                      |
              partial transcription <- WebSocket <- transcription streaming
                                                                      |
              GPIO0 press -> stop -> final text -> Hermes AI -> response on screen
```

## Key challenges solved

- esp_codec_dev_read returns 0 with Waveshare BSP -> use i2s_channel_read directly
- I2S stereo 2ch at 16kHz for mic capture
- WebSocket streaming with esp_websocket_client
- Stack overflow in LVGL task -> increased to 16KB
- Screen overlay conflicts -> removed global overlay, display only in app
- WiFi init: esp_netif_init() + esp_netif_create_default_wifi_sta() required

## Author

Remy Paul — [GitHub](https://github.com/remypaul78-cell)

## License

MIT