#pragma once

// The Core2 ran an Arduino voice assistant before. Takes over its Wi-Fi network and its name at the AI server, once,
// and only where this firmware has no setting yet. After door_service_init.
void legacy_settings_import(void);
