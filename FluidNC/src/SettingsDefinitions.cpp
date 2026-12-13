#include "SettingsDefinitions.h"
#include "Config.h"
#include "Screensaver.h"

StringSetting* config_filename;

StringSetting* build_info;

StringSetting* start_message;

IntSetting* status_mask;

IntSetting* sd_fallback_cs;

EnumSetting* message_level;

EnumSetting* completion_marking;
EnumSetting* api_v2_enable;

EnumSetting* next_file_ordering;

EnumSetting* screensaver_timeout;

enum_opt_t messageLevels = {
    // clang-format off
    { "None", MsgLevelNone },
    { "Error", MsgLevelError },
    { "Warning", MsgLevelWarning },
    { "Info", MsgLevelInfo },
    { "Debug", MsgLevelDebug },
    { "Verbose", MsgLevelVerbose },
    // clang-format on
};

enum_opt_t onoffOptions = { { "OFF", 0 }, { "ON", 1 } };

enum_opt_t nextFileOrderingOptions = {
    { "Oldest", 0 },
    { "Newest", 1 },
    { "A_to_Z", 2 },
    { "Z_to_A", 3 },
};

// Maps each Screensaver::Timeout wire string to its numeric value.
static enum_opt_t screensaverTimeoutOptions;
static void       build_screensaver_timeout_options() {
    for (int i = 0; i < Screensaver::kTimeoutCount; i++) {
        screensaverTimeoutOptions[Screensaver::timeout_wire(static_cast<Screensaver::Timeout>(i))] = static_cast<int8_t>(i);
    }
}

void make_coordinate(CoordIndex index, const char* name) {
    coords[index] = new Coordinates(name);
}

void make_settings() {
    Setting::init();

    // Propagate old coordinate system data to the new format if necessary.
    // G54 - G59 work coordinate systems, G28, G30 reference positions, etc
    make_coordinate(CoordIndex::G54, "G54");
    make_coordinate(CoordIndex::G55, "G55");
    make_coordinate(CoordIndex::G56, "G56");
    make_coordinate(CoordIndex::G57, "G57");
    make_coordinate(CoordIndex::G58, "G58");
    make_coordinate(CoordIndex::G59, "G59");
    make_coordinate(CoordIndex::G28, "G28");
    make_coordinate(CoordIndex::G30, "G30");
    make_coordinate(CoordIndex::G92, "G92");
    make_coordinate(CoordIndex::TLO, "TLO");
    coords_load_at_boot(coords, CoordIndex::End);

    message_level = new EnumSetting("Which Messages", EXTENDED, WG, NULL, "Message/Level", MsgLevelInfo, &messageLevels, NULL);

    // Bantam plotter: prefix completed files on the SD card with U+2713.
    // Default ON. See internal tracker.
    completion_marking = new EnumSetting(
        "Mark completed files on SD with checkmark prefix",
        EXTENDED, WG, NULL, "Bantam/CompletionMarking",
        1 /* default ON */, &onoffOptions, NULL);

    // d3 4.11 (ledger M7): device-side lever for the Serama v2a protocol.
    // Default OFF : /api/v2 job control has no authentication, so with it
    // ON anyone on the LAN can upload a file and start, pause and cancel jobs.
    // OFF makes every /api/v2 mutation 403 api_disabled; reads still work.
    // Turned on at the machine (Settings menu, "Turn App Control ON") or over
    // USB: $Bantam/ApiV2Enable=ON. Local-only: a network channel cannot change it.
    api_v2_enable = new EnumSetting("Enable /api/v2 mutations", EXTENDED, WG, NULL, "Bantam/ApiV2Enable", 0 /* default OFF */, &onoffOptions, NULL);
    api_v2_enable->setLocalOnly();

    // : persist the user's preferred ordering for Plot Next.
    // Default Oldest (0). The actual sort logic is the future Plot
    // Next consumer's responsibility — this stores the preference.
    next_file_ordering = new EnumSetting(
        "Next File Ordering for Plot Next",
        EXTENDED, WG, NULL, "Bantam/NextFileOrdering",
        0 /* default Oldest */, &nextFileOrderingOptions, NULL);

    build_screensaver_timeout_options();
    screensaver_timeout = new EnumSetting(
        "OLED Screensaver Timeout", EXTENDED, WG, NULL, "Bantam/ScreensaverTimeout",
        static_cast<int8_t>(Screensaver::kDefaultTimeout), &screensaverTimeoutOptions, NULL);

    config_filename = new StringSetting("Name of Configuration File", EXTENDED, WG, NULL, "Config/Filename", "config.yaml", 1, 50, NULL);

    // GRBL Numbered Settings
    status_mask = new IntSetting("What to include in status report", GRBL, WG, "10", "Report/Status", 1, 0, 3, NULL);

    sd_fallback_cs = new IntSetting("SD CS pin if not configured", EXTENDED, WG, NULL, "SD/FallbackCS", -1, -1, 40, NULL);

    build_info = new StringSetting("OEM build info for $I command", EXTENDED, WG, NULL, "Firmware/Build", "", 0, 20, NULL);

    start_message =
        new StringSetting("Message issued at startup", EXTENDED, WG, NULL, "Start/Message", "Grbl \\V [FluidNC \\B (\\R) \\H]", 0, 40, NULL);
}
