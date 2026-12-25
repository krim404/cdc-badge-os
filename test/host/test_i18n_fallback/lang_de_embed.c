// Host-test stand-in for the compiled-in assets/i18n/lang_de.json (EMBED_TXTFILES symbol).
const char kTestLangDe[] __asm__("_binary_lang_de_json_start") =
    "{\"core.lang_name\":\"Deutsch\",\"core.settings\":\"Einstellungen\","
    "\"core.main_menu\":\"Hauptmen\xC3\xBC\",\"core.cap_wifi\":\"WLAN\",\"core.a11y_day\":\"Tag %s\","
    "\"core.a11y_month\":\"Monat %u\",\"test.late\":\"%s sp\xC3\xA4t\","
    "\"test.no_glyph\":\"%s %\xE2\x80\x8Bn\",\"test.bad_utf8\":\"%s %\xFFs\"}";

// Host-test stand-in for the compiled-in assets/i18n/kbd_de.json.
const char kTestKbdDe[] __asm__("_binary_kbd_de_json_start") =
    "{\"name\":\"German\",\"keys\":{\"z\":\"1c\",\"y\":\"1d\"}}";
