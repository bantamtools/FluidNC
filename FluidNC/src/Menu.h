#pragma once

#include "List.h"
#include "SDFiles/SDFileTable.h"
#include "SDFiles/SDBrowser.h"
#include "Pairing/PairMenuText.h"  // the pure "Pair new device" screen model
#include <mutex>
#include <string>
#include <vector>

extern const char* git_info_short;

// : Settings menu labels of the app control toggle (Menu.cpp builds the
// entry, Protocol.cpp acts on the press). The label is the action offered.
inline constexpr const char* kAppControlOnLabel  = "Turn App Control ON";
inline constexpr const char* kAppControlOffLabel = "Turn App Control OFF";

// Wi-Fi items under Settings (Menu.cpp builds them, Protocol.cpp acts on the
// press). The label is the action offered.
inline constexpr const char* kWifiOnLabel     = "Turn Wi-Fi ON";
inline constexpr const char* kWifiOffLabel    = "Turn Wi-Fi OFF";
inline constexpr const char* kWifiRebootLabel = "Wi-Fi: Reboot to enable";
inline constexpr const char* kWifiStatusLabel = "Wi-Fi Status";

// Pairing items under Settings (Menu.cpp builds them, Protocol.cpp acts on the
// press). Hidden when the config forces Wi-Fi off, like App Control.
inline constexpr const char* kPairNewDeviceLabel = "Pair new device";
inline constexpr const char* kPairedDevicesLabel = "Paired devices";
inline constexpr const char* kForgetAllLabel     = "Forget all devices";
inline constexpr const char* kAllowOpenLabel     = "Allow open network access";
// Rows of the pairing confirm menu.
inline constexpr const char* kPairCancelLabel         = "Cancel";
inline constexpr const char* kPairForgetConfirmLabel  = "Yes, forget it";
inline constexpr const char* kPairForgetAllConfirm    = "Yes, forget all";
inline constexpr const char* kPairAllowOpenConfirm    = "Yes, allow open access";

enum class PairAction { None, ForgetOne, ForgetAll, AllowOpen };
// A row of the pairing confirm menu, by position: Cancel is the first row,
// the action is the last, and the rows between are text (a device name is
// user text and may equal any label).
enum class PairConfirmRow { None, Cancel, Text, Action };

class Menu : public List {

private:

    ListType *_main_menu, *_files_menu, *_jogging_menu, *_rss_menu, *_settings_menu, *_version_menu, *_run_menu, *_postrun_menu, *_current_menu, *_firmware_menu, *_config_menu, *_confirm_menu, *_homing_choice_menu, *_wifi_info_menu, *_next_file_ordering_menu, *_screensaver_menu, *_paired_menu, *_pair_confirm_menu, *_pair_window_menu;
    // The Paired devices rows as they were listed (index 0 of the menu is Back).
    std::vector<std::string> _paired_ids, _paired_labels;
    PairAction               _pair_action = PairAction::None;
    // The Settings "Access: ..." row , or nullptr when it is not
    // listed. Allocated at the longer label's length so refresh_access_row()
    // can rewrite it in place: a mode change made over the network (pairing,
    // Allow open) shows without rebuilding the list under a press.
    ListNodeType*            _access_row = nullptr;
    // "ID xxxx xxxx" for Wi-Fi Status , or empty. Read from the
    // Service in build_settings_menu (never on the polling task, which must
    // not take the Service's lock; see pair_lock()), since
    // rebuild_wifi_status also runs on the polling task. The kid changes
    // only at a factory reset, which restarts.
    std::string              _plotter_id;
    std::string              _pair_target_id;
    // "Pair new device". The rows' roles as last shown (the press acts on a
    // row by position, never by its text); the outcome kept from
    // CodeFlow::takeOutcome until the user presses OK; the last view of the
    // flow; and the screen they were built into, reused on every tick so a
    // countdown allocates nothing. All guarded by _pair_lock (see
    // pair_lock()).
    std::vector<Pairing::MenuText::PairRowRole> _pair_roles;
    Pairing::MenuText::Outcome                  _pair_outcome;
    Pairing::CodeFlow::View                     _pair_view {};
    Pairing::MenuText::Screen                   _pair_screen;
    // The live session whose screen was last shown (all zero with none):
    // Confirm and Reject act only on it (CodeFlow::confirm(now, id)).
    Pairing::Nonce16                            _pair_shown_id {};
    std::mutex                                  _pair_lock;
    sdfiles::SDFileTable _sd_table;
    sdfiles::SDBrowser _sd_browser;
    bool               _sd_browse_active = false;
    char               _sd_title_buf[sdfiles::kMaxNameLen + 1];
    std::string _recent_file_path;
    std::string _recent_file_name;
    bool _recent_file_is_new_upload;
    // The completed file (canonical, "/sd/..." for SD): written on the protocol task (a start's
    // open, the finish) and on the poller (InputFile's end), read by the OLED on the poller
    // (codex-verify #6). _completed_lock guards both strings; it is a leaf: nothing else is
    // locked, logged or blocked on while it is held.
    std::mutex  _completed_lock;
    std::string _completed_file_path;
    std::string _completed_file_name;
    bool _last_file_succeeded = true;
    bool _last_file_error = false;

    struct ListNodeType *get_active_tail(ListType *menu, int max_active_entries);
    void build();
    void build_settings_menu();
    void build_next_file_ordering_menu();
    void build_screensaver_menu();
    void format_screensaver_label(int index, bool chosen, char* out, size_t out_size);

public:

    Menu();
    ~Menu();

    sdfiles::SDFileTable& sd_table() { return _sd_table; }
    const sdfiles::SDFileTable& sd_table() const { return _sd_table; }
    sdfiles::SDBrowser& sd_browser() { return _sd_browser; }
    bool sd_browse_active() const { return _sd_browse_active; }
    void set_sd_browse_active(bool active) { _sd_browse_active = active; }

    bool is_files_menu();
    bool is_rss_menu();
    bool is_home_menu();
    bool is_run_menu();
    bool is_settings_menu();
    bool is_jogging_menu();
    bool is_version_menu();
    bool is_postrun_menu();
    bool is_firmware_menu();
    bool is_config_menu();
    bool is_confirm_menu();
    bool is_homing_choice_menu();
    bool is_wifi_info_menu();
    void rebuild_wifi_status();
    bool should_clear_on_entry(ListType* menu);
    void connect_rss_feed(ListType *feed);
    void print_current_menu();

    struct ListNodeType *get_active_head();
    struct ListNodeType *get_selected();
    void enter_submenu();
    void exit_submenu();
    ListType* add_directory(char *path, bool isBin = false, bool isCfg = false);
    bool add_sd_file(char *path, bool isBin = false, bool isCfg = false); // return whether we actually added it (hidden/trash files discarded)
    void prep_for_sd_update();
    void finish_sd_update();

    // Remove a single file entry from the cached menu by exact path
    // match. Returns true if found and removed; false otherwise.
    // Walks recursively into submenus. Empty parent submenus are left
    // in place (cosmetic). Path is base_path-relative form (e.g.,
    // "foo.gcode" or "sub/bar.gcode") — callers strip the "/sd/"
    // prefix before invoking. See SDMenuEvents.h.
    bool remove_sd_file_entry(const char *path);

    // Remove every cached file entry whose path equals dir_prefix or
    // starts with dir_prefix + "/". Returns count removed. Used for
    // recursive directory delete. Empty parent submenus left in place.
    // dir_prefix is base_path-relative.
    int remove_sd_subtree(const char *dir_prefix);

    void set_recent_file(char *path, bool from_upload = false);
    std::string get_recent_file_path() { return _recent_file_path; }
    std::string get_recent_file_name() { return _recent_file_name; }
    // The file a job ran, canonical ("/sd/dir/x.nc"; a LocalFS path as is), so a card directory
    // named sd is never taken for the mount. Logged SD-relative ("Completed path set to /dir/x.nc").
    void set_completed_file(const char *path);
    std::string get_completed_file_path();  // a copy, under _completed_lock
    std::string get_completed_file_name();  // a copy, under _completed_lock

    // Render-ready end-of-job state, computed from the arena marks at call time.
    struct PostrunState {
        bool        show_run_next;    // true => three-icon layout
        bool        folder_complete;  // true => show "All files complete!"
        std::string next_name;        // basename of the next file (empty if none)
        std::string next_path;        // base-relative path of the next file (for launch)
    };
    // Resolves the just-run file (get_completed_file_path) to its arena entry, then asks
    // NextRunFile for the next target and completion state. Safe when marking is disabled
    // or the file cannot be resolved (returns show_run_next = false).
    PostrunState compute_postrun_state();
    void set_last_file_succeeded(bool success) { _last_file_succeeded = success; }
    bool get_last_file_succeeded() { return _last_file_succeeded; }
    void set_last_file_error(bool e) { _last_file_error = e; }
    bool get_last_file_error() { return _last_file_error; }
    void return_to_run_menu();
    void go_to_postrun_menu();
    // Rebuilds the postrun menu entries to match next-file availability and sets the
    // default highlight. Call on postrun entry and after a HOLD-skip changes the next file.
    void rebuild_postrun_menu();
    void go_to_homing_choice_menu();
    // Re-activates SD arena browsing anchored at the files menu without
    // resetting the browser's current directory. The browser's current
    // directory persists across a file run, so this resumes the view where
    // the user left off.
    void resume_sd_browse();
    bool is_descendant_of(ListType* menu, ListType* ancestor);
    bool is_in_files_hierarchy();
    void update_selection(int max_active_entries, int enc_diff);
    bool is_full_width();
    void rebuild();
    void rebuild_settings_menu();

    // Pairing (Settings). The paired list is rebuilt from the Service each
    // time it is opened; a device row is chosen by position, then confirmed.
    bool       is_paired_menu() const { return _current_menu == _paired_menu; }
    bool       is_pair_confirm_menu() const { return _current_menu == _pair_confirm_menu; }
    // Rebuilds the paired list and shows it. False when out of memory: the
    // previous list (rows, IDs and labels together) and the current menu are
    // left as they were.
    bool       open_paired_menu();
    // Index into the listed devices of the selected row, or -1 (Back, the
    // empty-list row, or not in the paired menu).
    int        paired_selected_index();
    void       open_pair_confirm(PairAction action, int deviceIndex = -1);
    PairConfirmRow pair_confirm_selected_row();
    // Rewrites the Settings "Access: ..." row when the mode changed. Polling
    // task only (OLED::show_all): it is the only task that draws the row.
    void       refresh_access_row();
    PairAction pair_action() const { return _pair_action; }
    const std::string& pair_target() const { return _pair_target_id; }
    // Leave the confirm: back to the (rebuilt) paired list after a forget of
    // one device, else to Settings.
    void       close_pair_confirm();

    // "Pair new device" (Settings). Threading: the screen is refreshed by
    // pair_tick() on the polling task (OLED::processDisplayRefresh, every
    // 250 ms while the screen is current), and edited by the presses on the
    // protocol task (protocol_pairing_press). Both follow one lock order:
    //   pair_lock(), then the Service's _flows (pair_read, released before
    //   anything else), then the SD arena lock (show_pair_screen; the menu
    //   draw takes it too).
    // The tick only try-locks pair_lock() and never suspends a task. A press
    // takes pair_lock() and the arena lock BEFORE it suspends the polling
    // task, so the poller is never suspended holding either, and never calls
    // the Service while the poller is suspended or the arena lock is held.
    bool       is_pair_window_menu() const { return _current_menu == _pair_window_menu; }
    std::mutex& pair_lock() { return _pair_lock; }
    // The polling task's refresh. Skipped when a press holds pair_lock().
    // Returns whether the shown screen keeps the screensaver off (a live
    // window or session); false when skipped.
    bool       pair_tick();
    // Under pair_lock(), with no other lock held and the polling task
    // running: reads view(now) and, when none is kept, takeOutcome (in that
    // order: takeOutcome does not apply deadlines) through withBook.
    void       pair_read();
    // Under pair_lock(): build the screen from the last read and show it.
    void       pair_show();
    // Under pair_lock(): open the pair screen from Settings, with the
    // default row selected.
    void       open_pair_window_menu();
    // Under pair_lock(): leave the pair screen for Settings.
    void       close_pair_window_menu();
    void       clear_pair_outcome() { _pair_outcome = Pairing::MenuText::Outcome {}; }
    // Whether the last read has anything to show besides "Pairing closed".
    bool       pair_has_screen() const { return _pair_outcome.present || _pair_view.windowOpen || _pair_view.live; }
    // Show `s` on the pair screen. When its roles equal the shown roles the
    // existing rows' texts are rewritten in place and the selection is kept;
    // otherwise the rows are rebuilt and defaultRow is selected. Draws only
    // what changed. Takes the arena lock (recursive).
    void       show_pair_screen(const Pairing::MenuText::Screen& s);
    // The selected row's role (as an int), by position; -1 when the pair
    // screen is not current or no row is selected.
    int        pair_selected_role();
    // Under pair_lock(): the session id of the screen last shown.
    const Pairing::Nonce16& pair_shown_session() const { return _pair_shown_id; }

    // : persist the new ordering and update the indicator
    // (leading "✓ " vs "  ") on each entry of _next_file_ordering_menu
    // in place. Triggers a menu-only refresh_display so the user sees
    // the ✓ jump to the just-tapped entry without a full menu rebuild.
    // Index 0..3 maps to Oldest / Newest / A_to_Z / Z_to_A.
    void set_next_file_ordering_index(int index);

    // Returns 0..6 when the current menu is the screensaver submenu and a timeout entry
    // (not Back) is selected, else -1.
    int selected_screensaver_index();

    // Persists the timeout for index 0..6 and relabels the submenu entries in place.
    void set_screensaver_timeout_index(int index);

    ListType* firmware_menu() { return _firmware_menu; };
    ListType* config_menu() { return _config_menu; };
    ListType* files_menu() { return _files_menu; };
    const char* get_current_menu_title();
};
