# Embedded Assets (`assets/`)

- `vn_font_16.c` / `vn_font_16.h`: Lightweight 4bpp anti-aliased LVGL 8.x bitmap font (`234` glyphs, ~11 KB rodata) covering ASCII `0x20–0x7E`, full Vietnamese UTF-8 diacritics (`À–ỹ`, `Ă/ă`, `Đ/đ`, `Ơ/ơ`, `Ư/ư`), and punctuation (`°`, `–`, `—`, `…`, `•`), with `.fallback = &lv_font_montserrat_16` for LVGL built-in icons (`LV_SYMBOL_WIFI`, `LV_SYMBOL_BATTERY_*`, `LV_SYMBOL_BELL`, `LV_SYMBOL_AUDIO`).
- Chime PCM tones (`ChimeType::TouchHold`, `Doorbell`, `AccessDenied`, entry chime) are synthesized at runtime in `core2_audio_codec` to keep firmware flash footprint small.
