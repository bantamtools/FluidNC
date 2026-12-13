#include "Menu.h"
#include "CompletionMark.h"        // : kPrefixLen, has_completion_prefix
#include "Machine/MachineConfig.h"
#include "SettingsDefinitions.h"   // : completion_marking
#include "Screensaver.h"
#include "Pairing/PairMenuText.h"
#include "Pairing/PairingService.h"
#include "Pairing/FlowBook.h"
#include "WebUI/WifiConfig.h"
#include "SDFiles/MenuSortConfig.h"   // menuSortMode for the live re-sort
#include "SDFiles/NextRunFile.h"
#include "SDFiles/SDMenu.h"
#include "Driver/sdmmc.h"             // sd_card_is_present, sd_unavailable_msg
#include <cstring>  // strrchr
#include <new>      // std::bad_alloc: open_paired_menu stages its rows
#include <mutex>    // std::lock_guard — arena lock for the live re-sort
#include <Esp.h>
#include <WiFi.h>

// Constructor
Menu::Menu()
    : _sd_table(sdfiles::kInitialArenaBytes, sdfiles::kInitialMaxEntries) {

    // Allocate memory for the menus
    _main_menu = new struct ListType;
    _run_menu = new struct ListType;
    _files_menu = new struct ListType;
    _jogging_menu = new struct ListType;
    // _rss_menu is handled by RSSReader
    _rss_menu = nullptr;
    _settings_menu = new struct ListType;
    _version_menu = new struct ListType;
    _postrun_menu = new struct ListType;
    _firmware_menu = new struct ListType;
    _config_menu = new struct ListType;
    _confirm_menu = new struct ListType;
    _homing_choice_menu = new struct ListType;
    _wifi_info_menu = new struct ListType;
    _next_file_ordering_menu = new struct ListType;
    _screensaver_menu = new struct ListType;
    _paired_menu = new struct ListType;
    _pair_confirm_menu = new struct ListType;
    _pair_window_menu = new struct ListType;
    // _fw_update_menu = new struct ListType;

    // Initialize the menus
    init(_main_menu, NULL);
    init(_run_menu, _main_menu); // unused currently
    init(_files_menu, _main_menu);
    init(_settings_menu, _main_menu);
    init(_jogging_menu, _settings_menu);
    init(_version_menu, _settings_menu);
    init(_postrun_menu, _main_menu);
    init(_firmware_menu, _settings_menu);
    init(_config_menu, _settings_menu);
    init(_confirm_menu, _settings_menu);
    init(_homing_choice_menu, _jogging_menu);
    init(_wifi_info_menu, _settings_menu);
    init(_next_file_ordering_menu, _settings_menu);
    init(_screensaver_menu, _settings_menu);
    init(_paired_menu, _settings_menu);
    init(_pair_confirm_menu, _paired_menu);
    init(_pair_window_menu, _settings_menu);

    // Set main menu as current
    _current_menu = _main_menu;

    // Initialize menu titles
    strcpy(_main_menu->title, "Main Menu");
    strcpy(_files_menu->title, "Select G-Code file");
    strcpy(_settings_menu->title, "Settings");
    strcpy(_jogging_menu->title, "Jog mode");
    strcpy(_version_menu->title, "Version");
    strcpy(_postrun_menu->title, "Plot Complete");
    strcpy(_firmware_menu->title, "Update Firmware");
    strcpy(_config_menu->title, "Update Config");
    strcpy(_confirm_menu->title, "Confirm");
    strcpy(_homing_choice_menu->title, "Machine Not Homed");
    strcpy(_run_menu->title, "Run Menu");
    strcpy(_wifi_info_menu->title, kWifiStatusLabel);
    strcpy(_next_file_ordering_menu->title, "Next File Ordering");
    strcpy(_screensaver_menu->title, "Screensaver");
    strcpy(_paired_menu->title, "Paired devices");
    strcpy(_pair_confirm_menu->title, "Confirm");
    strcpy(_pair_window_menu->title, kPairNewDeviceLabel);

    _recent_file_is_new_upload = false;

    // Build the initial menu
    build();
}

// Destructor
Menu::~Menu() {

    // Set main menu as none
    _current_menu = nullptr;

    // Remove all the menu nodes
    remove_entries(_version_menu);
    remove_entries(_jogging_menu);
    remove_entries_recursive(_files_menu);     // Use recursive for dynamic directories
    remove_entries_recursive(_firmware_menu);  // Use recursive for dynamic directories
    remove_entries_recursive(_config_menu);    // Use recursive for dynamic directories
    remove_entries(_settings_menu);
    remove_entries(_run_menu);
    remove_entries(_main_menu);
    remove_entries(_postrun_menu);
    remove_entries(_confirm_menu);
    remove_entries(_homing_choice_menu);
    remove_entries(_wifi_info_menu);
    remove_entries(_next_file_ordering_menu);
    remove_entries(_screensaver_menu);
    remove_entries(_paired_menu);
    remove_entries(_pair_confirm_menu);
    remove_entries(_pair_window_menu);

    // Deallocate memory for the menus
    delete(_version_menu);
    delete(_jogging_menu);
    delete(_files_menu);
    delete(_firmware_menu);
    delete(_config_menu);
    delete(_settings_menu);
    delete(_run_menu);
    delete(_main_menu);
    delete(_postrun_menu);
    delete(_confirm_menu);
    delete(_homing_choice_menu);
    delete(_wifi_info_menu);
    delete(_next_file_ordering_menu);
    delete(_screensaver_menu);
    delete(_paired_menu);
    delete(_pair_confirm_menu);
    delete(_pair_window_menu);
}

// Returns true if the current menu is the files menu
 bool Menu::is_files_menu(void) {
    return (_current_menu == _files_menu);
}

// Returns true if the current menu is the RSS menu
 bool Menu::is_rss_menu(void) {
    return (_current_menu == _rss_menu);
}

bool Menu::is_home_menu(void) {
    return (_current_menu == _main_menu);
}
bool Menu::is_run_menu(void) {
    return (_current_menu == _run_menu);
}
bool Menu::is_settings_menu(void) {
    return (_current_menu == _settings_menu);
}
bool Menu::is_jogging_menu(void) {
    return (_current_menu == _jogging_menu);
}
bool Menu::is_version_menu(void) {
    return (_current_menu == _version_menu);
}
bool Menu::is_postrun_menu(void) {
    return (_current_menu == _postrun_menu);
}
bool Menu::is_firmware_menu(void){
    return (_current_menu == _firmware_menu);
}
bool Menu::is_config_menu(void){
    return (_current_menu == _config_menu);
}
bool Menu::is_confirm_menu(void) {
    return (_current_menu == _confirm_menu);
}
bool Menu::is_homing_choice_menu(void) {
    return (_current_menu == _homing_choice_menu);
}
bool Menu::is_wifi_info_menu(void) {
    return (_current_menu == _wifi_info_menu);
}

bool Menu::should_clear_on_entry(ListType* menu) {
    // Clear screen when entering these menu types to eliminate display artifacts
    return (menu == _jogging_menu ||     // Jogging menu has real-time position updates
            menu == _settings_menu ||    // Settings menu benefits from clean slate
            menu == _files_menu);        // File menu benefits from clean slate
}

// Connects the RSS feed to the menu system
void Menu::connect_rss_feed(ListType *feed) {

    // Hook up RSS menu to feed directly
    _rss_menu = feed;

    // Initialize and connect into menu system
    init(_rss_menu, _settings_menu);
    add_entry(_settings_menu, _rss_menu, NULL, "RSS Feed");
    add_entry(_rss_menu, NULL, NULL, BACK_LABEL);
}

void Menu::print_current_menu() {
    if(is_files_menu()){
        log_info("Files Menu");
    } else if (is_firmware_menu()){
        log_info("Firmware Menu");
    } else if (is_config_menu()){
        log_info("Config Menu");
    } else if (is_home_menu()) {
        log_info("Home Menu");
    } else if (is_postrun_menu()) {
        log_info("Postrun Menu");
    } else if (is_rss_menu()){
        log_info("RSS Menu");
    } else if (is_settings_menu()){
        log_info("Settings Menu");
    } else {
        log_info("Some other menu");
    }
}

const char* Menu::get_current_menu_title() {
    // While browsing into a subfolder, show that folder's name as the header.
    if (_sd_browse_active && _sd_browser.currentDir() != sdfiles::kRootParent) {
        std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
        _sd_table.copyName(_sd_browser.currentDir(), _sd_title_buf, sizeof(_sd_title_buf));
        return _sd_title_buf;
    }
    if (_current_menu && _current_menu->title[0] != '\0') {
        return _current_menu->title;
    }
    // Fallback for any menu without a title
    return "Menu";
}

// Returns the active menu head
struct ListNodeType *Menu::get_active_head(void) {
    return _current_menu->active_head;
}

// Returns the selected entry
struct ListNodeType *Menu::get_selected(void) {

    // Traverse the list and print out each menu entry name
    ListNodeType *entry = _current_menu->active_head; // Start at the beginning of the active window
    int i = 0;
    while (entry) {

        // Found selected entry
        if (entry->selected)
            break;

        // Advance the line and pointer
        entry = entry->next;
    }

    return entry;
}

// Helper function to enter a submenu
void Menu::enter_submenu(void) {

    ListNodeType *selected_entry = get_selected();

    // Check if entry has a submenu
    if (selected_entry->child) {

        // Make the submenu active
        _current_menu = selected_entry->child;      

        // Clear screen for certain menu types to eliminate display artifacts
        if (should_clear_on_entry(_current_menu) && config->_oled) {
            config->_oled->clear();
        }

        // Special handling for jog menu - show initial header
        if (_current_menu == _jogging_menu && config->_oled) {
            config->_oled->showJogHeaderFast(false);  // Show "Jog mode" header
        }

        // SD views render/navigate from the arena (SDBrowser), not the legacy List.
        if (_current_menu == _files_menu || _current_menu == _firmware_menu ||
            _current_menu == _config_menu) {
            sdfiles::FileClass cls = (_current_menu == _firmware_menu) ? sdfiles::FileClass::Firmware
                                   : (_current_menu == _config_menu)   ? sdfiles::FileClass::Config
                                                                       : sdfiles::FileClass::Gcode;
            _sd_browser.open(cls);
            _sd_browse_active = true;
            // Empty class list (only the Back row remains): show a message and back
            // out. Distinguish no card from a card with no files of this type.
            size_t row_count;
            {
                std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
                row_count = _sd_browser.rowCount(_sd_table);
            }
            if (row_count == 1) {  // only the Back row
                const char* empty_msg;
                if (!sd_card_is_present()) {
                    empty_msg = sd_unavailable_msg();
                } else if (_current_menu == _firmware_menu) {
                    empty_msg = "No firmware files\non microSD Card";
                } else if (_current_menu == _config_menu) {
                    empty_msg = "No config files\non microSD Card";
                } else {
                    empty_msg = "No G-Code files\non microSD Card";
                }
                log_info("No files of the selected type on SD");
                config->_oled->popup_msg(empty_msg, 0);
                _sd_browse_active = false;
                exit_submenu();
                return;
            }
            // Non-empty G-code view selects the first entry past the Back row; the
            // firmware/config views keep the Back row selected.
            if (_current_menu == _files_menu) {
                std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
                _sd_browser.moveSelection(_sd_table, 1, 4);  // select first entry past Back
            }
        }

        // Refresh the display
        if (config->_oled) {
            config->_oled->refresh_display();
        }
    }
}

// Helper function to exit a submenu
void Menu::exit_submenu(void) {

    // Check if submenu has an upper menu
    if (_current_menu->parent) {
    
        // Make the upper menu active
        _current_menu = _current_menu->parent;

        // Refresh the display
        if (config->_oled) {
            config->_oled->refresh_display();
        }
    }
}

void Menu::return_to_run_menu() {
    _current_menu = _run_menu;
    // Refresh the display
    if (config->_oled) {
        config->_oled->refresh_display();
    }
}
void Menu::go_to_postrun_menu() {
    // Postrun is not an SD-browse screen; clear the browse flag so its buttons are
    // handled by the postrun arms, not the SD-browser dispatch.
    _sd_browse_active = false;
    // Sort the arena to the Next File Ordering once here so the per-render
    // compute_postrun_state() can query without re-sorting. Lock scoped tightly to the
    // mutation, mirroring set_next_file_ordering_index; released before
    // rebuild_postrun_menu(), which re-locks via compute_postrun_state().
    {
        std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
        _sd_table.rebuildIndex(sdfiles::menuSortMode());
    }
    rebuild_postrun_menu();
    _current_menu = _postrun_menu;
    // OLED already refreshes when it calls this
    if(config->_oled){
        config->_oled->refresh_display();
    }
}

void Menu::rebuild_postrun_menu() {
    PostrunState st = compute_postrun_state();

    remove_entries(_postrun_menu);
    add_entry(_postrun_menu, NULL, NULL, BACK_LABEL);
    if (st.show_run_next) {
        add_entry(_postrun_menu, NULL, NULL, "Run Next (HOLD to skip)");
    }
    if (!_last_file_error) {
        add_entry(_postrun_menu, NULL, NULL, "Run Again");
    }

    // add_entry selects the first entry (Back). Move the default highlight:
    //   file error -> Run Next if available, else Back; success + a next file -> Run Next;
    //   any user cancel -> Run Again; done (no next, success) -> leave Back highlighted.
    const char* want = nullptr;
    if (_last_file_error) {
        want = st.show_run_next ? "Run Next (HOLD to skip)" : nullptr;  // else Back stays selected
    } else if (!_last_file_succeeded) {
        want = "Run Again";
    } else if (st.show_run_next) {
        want = "Run Next (HOLD to skip)";
    }  // else: leave Back selected (done screen)

    if (want != nullptr) {
        ListNodeType* e = _postrun_menu->head;
        while (e) {
            e->selected = (e->display_name && strcmp(e->display_name, want) == 0);
            e = e->next;
        }
        _postrun_menu->active_head = _postrun_menu->head;  // all entries fit the window
    }
}

void Menu::go_to_homing_choice_menu() {
    _current_menu = _homing_choice_menu;
    if(config->_oled){
        config->_oled->refresh_display();
    }
}

bool Menu::is_descendant_of(ListType* menu, ListType* ancestor) {
    if (!menu || !ancestor) {
        return false;
    }
    ListType* current = menu;
    while (current && current != ancestor) {
        current = current->parent;
    }
    return (current == ancestor);
}

bool Menu::is_in_files_hierarchy() {
    return (_current_menu == _files_menu || is_descendant_of(_current_menu, _files_menu));
}

// Helper function to return the active tail
struct ListNodeType *Menu::get_active_tail(ListType *menu, int max_active_entries) {

    bool active_area = false;
    struct ListNodeType *entry;
    int num_active_nodes = 0;

    // Traverse the linked list
    entry = menu->head;  // Reset to head
    while (entry->next && num_active_nodes < (max_active_entries - 1)) {

        // Count the active window nodes
        if (entry == menu->active_head) {
            active_area = true;
        }
        if (active_area) {
          num_active_nodes++;  
        }

        // Go to the next entry
        entry = entry->next;
    }
    return entry;
}

// Helper function to add directory to files menu
ListType* Menu::add_directory(char *path, bool isBin, bool isCfg) {
    //char *path_copy = strdup(path);
    char *token = strtok(path, "/");
    ListType *current_menu;
    if(isBin){
        current_menu = _firmware_menu;
    } else if(isCfg) {
        current_menu = _config_menu;
    } else {
        current_menu = _files_menu;
    }
   

    while (token != NULL) {
        bool found = false;

        char token_copy[80];
        token_copy[0] = '\0'; // clear any data from previous loop
        strncat(token_copy, token, 76);
        strncat(token_copy, "/", 2); // append '/' to folder name in menu
        
        // Save the current folder name for potential title use
        char folder_name[80];
        strncpy(folder_name, token, 79);
        folder_name[79] = '\0';

        for (ListNodeType *entry = current_menu->head; entry != NULL; entry = entry->next) {
            if (strcmp(entry->display_name, token_copy) == 0 && entry->child != NULL) {
                current_menu = entry->child;
                found = true;
                break;
            }
        }

        // advance token here so we can test whether we're looking at the final (file) token
        token = strtok(NULL, "/");

        //if (!found && strstr(token, ".gcode") == NULL) { // only make new menu if we're not at the .gcode file at the end
        if (!found && token != NULL) { // only make new menu if we're not at the file at the end
            ListType *new_menu = new ListType;

            // Check for allocation failure
            if (new_menu == NULL) {
                log_error("Failed to allocate directory menu (heap: " << ESP.getFreeHeap() << " bytes)");
                return current_menu;  // Return current menu instead of NULL to handle gracefully
            }

            init(new_menu, current_menu);
            // Set folder name as title (without trailing slash)
            strcpy(new_menu->title, folder_name);
            // Add a "Back" button at the start of each new submenu
            prep(new_menu);
//            log_info("Adding menu entry for folder: " << token_copy);
            if (!add_entry(current_menu, new_menu, NULL, token_copy)) {
                // Failed to add entry, clean up and return
                remove_entries(new_menu);  // Free the BACK_LABEL entry first
                delete new_menu;
                return current_menu;
            }
            current_menu = new_menu;
        }

        //free(token_copy);
        //token = strtok(NULL, "/");
    }

    //free(path_copy);
    return current_menu;
}


// Updated function to add SD file to files menu with directory structure
bool Menu::add_sd_file(char *path, bool isBin, bool isCfg) {
//    log_info("add_sd_file initial path: " << path);

    // Filter out trashed/hidden files and folders
    if (strncmp(path, "/.", 2) == 0) { // entire path (initial folder) starts with '.'
        //log_info("Discarded hidden path: " << path);
        return false;
    }

    // Create directory structure in the menu
    char *path_copy = strdup(path);
    if (path_copy == NULL) {
        log_warn("Failed to allocate memory for path copy");
        return false;
    }

    ListType *file_menu = add_directory(path_copy, isBin, isCfg);
    free(path_copy);

    // Check if directory creation succeeded
    if (file_menu == NULL) {
        log_warn("Failed to create directory structure for: " << path);
        return false;
    }

    // Extract the display name from the full path
    char *filename = strrchr(path, '/') + 1;

    // Filter again for trashed/hidden files
    if (strncmp(filename, ".", 1) == 0) { // file starts with '.'
//        log_info("Discarded hidden file: " << path);
        return false;
    }

//    log_info("Adding menu entry for filepath: " << path);
    // Add the file to the correct submenu.
    //
    // Reserve CompletionMark::kPrefixLen bytes of slack at the end of
    // the path allocation so a later mark/unmark can shift the basename
    // in place without reallocating.
    if (!add_entry(file_menu, NULL, path, filename, /*updated=*/false,
                   /*extra_path_capacity=*/CompletionMark::kPrefixLen)) {
        log_warn("Failed to add file to menu: " << path);
        return false;
    }
//    add_entry(_files_menu, NULL, path, filename);
    return true;
}

// Helper function to prep for updated SD file list
void Menu::prep_for_sd_update(void) {
    uint32_t heap_start = ESP.getFreeHeap();
    float heap_kb_start = heap_start / 1024.0;

#ifdef DEBUG_STACK_USAGE
    const uint32_t STACK_TOTAL_WORDS = 6144; // From ARDUINO_LOOP_STACK_SIZE in main.cpp
    uint32_t stack_words_start = uxTaskGetStackHighWaterMark(NULL);
    float stack_kb_start = (stack_words_start * 4) / 1024.0;
    float stack_total_kb = (STACK_TOTAL_WORDS * 4) / 1024.0;
    uint32_t stack_used_pct = ((STACK_TOTAL_WORDS - stack_words_start) * 100) / STACK_TOTAL_WORDS;
    log_info("SD file list load START - Stack: " << stack_kb_start << " kB free / " << stack_total_kb << " kB total (" << stack_used_pct << "% used) | Heap: " << heap_kb_start << " kB free");
#else
    log_info("SD file list load START - Heap: " << heap_kb_start << " kB free");
#endif

    // If currently in any file-browsing menu tree, reset to safe location before destroying dynamic menus
    if (is_in_files_hierarchy() && _current_menu != _files_menu) {
        _current_menu = _files_menu;
    } else if (is_firmware_menu() || is_descendant_of(_current_menu, _firmware_menu)) {
        _current_menu = _firmware_menu;
    } else if (is_config_menu() || is_descendant_of(_current_menu, _config_menu)) {
        _current_menu = _config_menu;
    }

    // Use recursive cleanup for all file-browsing menus to free dynamic directory structures
    if (_files_menu->head) {
        remove_entries_recursive(_files_menu);
    }
    add_entry(_files_menu, NULL, NULL, BACK_LABEL);

    if (_firmware_menu->head) {
        remove_entries_recursive(_firmware_menu);
    }
    add_entry(_firmware_menu, NULL, NULL, BACK_LABEL);

    if (_config_menu->head) {
        remove_entries_recursive(_config_menu);
    }
    add_entry(_config_menu, NULL, NULL, BACK_LABEL);

    uint32_t heap_cleared = ESP.getFreeHeap();
    float heap_kb_cleared = heap_cleared / 1024.0;

#ifdef DEBUG_STACK_USAGE
    uint32_t stack_words_cleared = uxTaskGetStackHighWaterMark(NULL);
    float stack_kb_cleared = (stack_words_cleared * 4) / 1024.0;
    uint32_t stack_used_pct_cleared = ((STACK_TOTAL_WORDS - stack_words_cleared) * 100) / STACK_TOTAL_WORDS;
    log_info("SD file list CLEARED - Stack: " << stack_kb_cleared << " kB free / " << stack_total_kb << " kB total (" << stack_used_pct_cleared << "% used) | Heap: " << heap_kb_cleared << " kB free");
#else
    log_info("SD file list CLEARED - Heap: " << heap_kb_cleared << " kB free");
#endif
}

void Menu::finish_sd_update(void) {
    uint32_t heap_end = ESP.getFreeHeap();
    float heap_kb_end = heap_end / 1024.0;

#ifdef DEBUG_STACK_USAGE
    const uint32_t STACK_TOTAL_WORDS = 6144;
    uint32_t stack_words_end = uxTaskGetStackHighWaterMark(NULL);
    float stack_kb_end = (stack_words_end * 4) / 1024.0;
    float stack_total_kb = (STACK_TOTAL_WORDS * 4) / 1024.0;
    uint32_t stack_used_pct_end = ((STACK_TOTAL_WORDS - stack_words_end) * 100) / STACK_TOTAL_WORDS;
    log_info("SD file list load END - Stack: " << stack_kb_end << " kB free / " << stack_total_kb << " kB total (" << stack_used_pct_end << "% used) | Heap: " << heap_kb_end << " kB free");
#else
    log_info("SD file list load END - Heap: " << heap_kb_end << " kB free");
#endif
}

void Menu::resume_sd_browse() {
    _current_menu = _files_menu;
    _sd_browse_active = true;
    if (config->_oled) {
        config->_oled->refresh_display();
    }
}

// Walks list recursively looking for an entry matching path,
// returning both the node and the ListType that owns it (out_parent).
// Returns nullptr when not found.
static ListNodeType* find_file_entry_with_parent(ListType* list,
                                                 const char* path,
                                                 ListType*& out_parent) {
    if (list == nullptr) return nullptr;
    for (ListNodeType* node = list->head; node != nullptr; node = node->next) {
        if (node->path != nullptr && strcmp(node->path, path) == 0) {
            out_parent = list;
            return node;
        }
        if (node->child != nullptr) {
            ListNodeType* hit =
                find_file_entry_with_parent(node->child, path, out_parent);
            if (hit != nullptr) return hit;
        }
    }
    return nullptr;
}

// SD entries can live in any of three root menus: _files_menu
// (gcode/nc/txt), _firmware_menu (.bin), _config_menu (.yaml). The
// populate function clears and rebuilds all three, so incremental
// removal must search all three to match.
static ListNodeType* find_sd_entry_with_parent(ListType* files_root,
                                               ListType* firmware_root,
                                               ListType* config_root,
                                               const char* path,
                                               ListType*& out_parent) {
    ListNodeType* hit =
        find_file_entry_with_parent(files_root, path, out_parent);
    if (hit != nullptr) return hit;
    hit = find_file_entry_with_parent(firmware_root, path, out_parent);
    if (hit != nullptr) return hit;
    return find_file_entry_with_parent(config_root, path, out_parent);
}

// Splice `node` out of `parent`'s doubly-linked list and free it.
// Maintains five invariants (mirrors List::add_entry / remove_entries
// patterns -- a non-empty list always has exactly one node with
// selected==true, anchored by active_head):
//   1. prev/next chain: predecessor's next, successor's prev.
//   2. parent->head: if removing the head, advance to next.
//   3. parent->active_head: if it pointed to the removed node,
//      advance to next (or fall back to head if next is null).
//   4. Selection: if the removed node was selected, transfer
//      selected=true to parent->active_head (the new "current"
//      entry). Without this, get_selected() walks the chain and
//      returns nullptr; protocol_do_enter then derefs nullptr and
//      crashes (EXCVADDR=0x0000000c, the offset of display_name).
//   5. display_name lives inside the path buffer for file entries
//      (see ListNodeType comments), so freeing path also frees
//      display_name -- null both pointers before/together.
static void splice_and_free_node(ListType* parent, ListNodeType* node) {
    ListNodeType* prev = node->prev;
    ListNodeType* next = node->next;
    bool was_selected = node->selected;

    if (parent->head == node) {
        parent->head = next;
    }
    if (parent->active_head == node) {
        parent->active_head = next ? next : parent->head;
    }
    if (prev != nullptr) {
        prev->next = next;
    }
    if (next != nullptr) {
        next->prev = prev;
    }

    // Transfer selection if needed. parent->active_head, if non-null,
    // is the right new "current" entry; if the list is now empty the
    // selection invariant is vacuous.
    if (was_selected && parent->active_head != nullptr) {
        parent->active_head->selected = true;
    }

    if (node->path != nullptr) {
        node->display_name = nullptr;  // points into path; invalidate first
        free(node->path);
        node->path = nullptr;
    }
    free(node);
}

bool Menu::remove_sd_file_entry(const char* path) {
    if (path == nullptr) return false;
    ListType* parent = nullptr;
    ListNodeType* node = find_sd_entry_with_parent(
        _files_menu, _firmware_menu, _config_menu, path, parent);
    if (node == nullptr || parent == nullptr) {
        return false;
    }
    splice_and_free_node(parent, node);
    return true;
}

// True if path equals dir_prefix exactly or begins with dir_prefix
// + "/". Avoids false positives like "sub2" matching prefix "sub".
static bool path_matches_subtree(const char* path,
                                 const char* dir_prefix,
                                 size_t prefix_len) {
    if (strncmp(path, dir_prefix, prefix_len) != 0) return false;
    char tail = path[prefix_len];
    return tail == '\0' || tail == '/';
}

// Walks parent's children removing any node whose path matches the
// subtree. Recurses into submenus first so nested matches are caught
// even if the directory entry itself does not match the prefix.
// Returns count removed at this level and below.
//
// Uses splice_and_free_node so prev/next/active_head invariants are
// maintained -- the doubly-linked list must stay walkable in both
// directions, and Menu's get_selected() walks from
// ListType::active_head, so a stale active_head causes a
// LoadProhibited crash on the next menu interaction.
static int remove_subtree_walk(ListType* list,
                               const char* dir_prefix,
                               size_t prefix_len) {
    if (list == nullptr) return 0;
    int removed = 0;
    ListNodeType* node = list->head;
    while (node != nullptr) {
        ListNodeType* next = node->next;  // capture before potential free
        if (node->child != nullptr) {
            removed += remove_subtree_walk(node->child, dir_prefix, prefix_len);
        }
        bool match = node->path != nullptr &&
                     path_matches_subtree(node->path, dir_prefix, prefix_len);
        if (match) {
            splice_and_free_node(list, node);
            ++removed;
        }
        node = next;
    }
    return removed;
}

int Menu::remove_sd_subtree(const char* dir_prefix) {
    if (dir_prefix == nullptr) return 0;
    size_t prefix_len = strlen(dir_prefix);
    int removed = 0;
    // Walk all three SD-content roots; a recursive directory delete
    // can sweep through gcode/firmware/config files indiscriminately
    // on disk, so the cache walk has to mirror that.
    if (_files_menu)    removed += remove_subtree_walk(_files_menu,    dir_prefix, prefix_len);
    if (_firmware_menu) removed += remove_subtree_walk(_firmware_menu, dir_prefix, prefix_len);
    if (_config_menu)   removed += remove_subtree_walk(_config_menu,   dir_prefix, prefix_len);
    return removed;
}

// Store path and filename of most recent file on SD card
void Menu::set_recent_file(char *path, bool from_upload) {
    if (from_upload) {
        _recent_file_path = path;
        _recent_file_name = strrchr(path, '/') + 1;
        _recent_file_is_new_upload = true;
        log_info("Recent path set to new upload " << path);
    } else if (!_recent_file_is_new_upload) { // only allow setting from SD refresh if we haven't had a new upload
        _recent_file_path = path;
        _recent_file_name = strrchr(path, '/') + 1;
        log_info("Recent path set to " << path);
    } else {
        log_info("Recent file not from upload denied");
    }
}

// The SD-relative form of a canonical SD path ("/sd/a.nc" -> "/a.nc"); any other path as is.
static const char* sd_relative(const char* path) {
    return std::strncmp(path, "/sd/", 4) == 0 ? path + 3 : path;
}

// Store path and filename of the file we're running (canonical). The new strings are built
// outside the lock and swapped in under it; the old ones are freed after it.
void Menu::set_completed_file(const char *path) {
    if (!path) {
        path = "";
    }
    // The name follows the last '/'; with none, the whole path (never nullptr + 1).
    const char* slash = strrchr(path, '/');
    std::string newPath(path);
    std::string newName(slash ? slash + 1 : path);
    {
        std::lock_guard<std::mutex> lk(_completed_lock);
        _completed_file_path.swap(newPath);
        _completed_file_name.swap(newName);
    }
    log_info("Completed path set to " << sd_relative(path));
}

std::string Menu::get_completed_file_path() {
    std::lock_guard<std::mutex> lk(_completed_lock);
    return _completed_file_path;
}

std::string Menu::get_completed_file_name() {
    std::lock_guard<std::mutex> lk(_completed_lock);
    return _completed_file_name;
}

Menu::PostrunState Menu::compute_postrun_state() {
    PostrunState st{false, false, std::string(), std::string()};

    // The whole feature rides on the completion marks; with marking off there is no
    // queue to advance.
    if (!CompletionMark::completion_marking_enabled()) {
        return st;
    }

    std::string j;  // a copy under the leaf lock, released before the arena lock below
    {
        std::lock_guard<std::mutex> lk(_completed_lock);
        j = _completed_file_path;
    }
    if (j.empty()) {
        return st;
    }
    // The table's card-relative form: the canonical path without its "/sd" mount. Every
    // completed path is canonical, so a card directory named sd is never stripped. A LocalFS
    // path is not on the card: it resolves to nothing.
    if (std::strncmp(j.c_str(), "/sd/", 4) != 0) {
        return st;
    }
    const char* rel = j.c_str() + 3;

    // Hold the arena lock across the whole multi-step read — id-resolution through the
    // value copy-out into st — per SDFileTable::mutex()'s contract, so the poller core
    // never observes a half-rebuilt index mid-read. Recursive mutex; released on return
    // after st (which owns its strings) is copied out. The index is kept in Next File
    // Ordering by go_to_postrun_menu() on entry, so we query without re-sorting here.
    std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
    sdfiles::EntryId jId = SDMenu::resolvePath(_sd_table, rel);
    if (jId == sdfiles::kInvalidEntry) {
        return st;  // cannot locate the just-run file (e.g. card swapped)
    }
    sdfiles::EntryId dir = _sd_table.parent(jId);

    st.folder_complete = sdfiles::folderComplete(_sd_table, dir);

    sdfiles::EntryId n = sdfiles::nextRunFile(_sd_table, dir, jId);
    if (n != sdfiles::kInvalidEntry) {
        // Only advertise Run Next if we can also produce a launchable path: marked
        // directories keep their ✓ or ✗ (the real on-disk path), the unmarked leaf is
        // bare. If it fails (path too long or too deep), treat it as "no next file".
        char pathbuf[LIST_NAME_MAX_PATH];
        if (_sd_table.launchPath(n, pathbuf, sizeof(pathbuf))) {
            char nm[sdfiles::kMaxNameLen + 1];
            _sd_table.copyName(n, nm, sizeof(nm));
            st.show_run_next = true;
            st.next_name = nm;
            st.next_path = pathbuf;
        }
    }
    return st;
}

// Builds the menu system
void Menu::build(void) {
    // Main Menu
    add_entry(_main_menu, _files_menu, NULL, "Browse Files");
    add_entry(_main_menu, NULL, NULL, "Home");

    add_entry(_main_menu, _settings_menu, NULL, "Settings");
    // add_entry(_main_menu, _run_menu, NULL, "Run Files");

    // // Run Menu // not currently used
    // add_entry(_run_menu, NULL, NULL, BACK_LABEL);
    // add_entry(_run_menu, NULL, NULL, "Run Latest");
    // add_entry(_run_menu, _files_menu, NULL, "Browse SD");

    // Jogging Menu
    add_entry(_jogging_menu, NULL, NULL, BACK_LABEL);
    
    // Add jog entries for configured axes (limit to 3 for display)
    if (config && config->_axes && config->_axes->_numberAxis > 0) {
        int jog_entries = 0;
        
        // Define preferred axis order per machine type
        int axis_order[3];
        switch (config->getMachineType()) {
            case Machine::MachineType::EggBot:
                // EggBot: A (egg), B (pen), Z (lift)
                axis_order[0] = A_AXIS;
                axis_order[1] = B_AXIS; 
                axis_order[2] = Z_AXIS;
                break;
                
            // Add future machine types here:
            // case Machine::MachineType::FutureMachine:
            //     axis_order[0] = ?_AXIS;
            //     axis_order[1] = ?_AXIS;
            //     axis_order[2] = ?_AXIS;
            //     break;
                
            default:
                // Default for all other machines: X, Y, Z
                axis_order[0] = X_AXIS;
                axis_order[1] = Y_AXIS;
                axis_order[2] = Z_AXIS;
                break;
        }
        
        // Add jog entries in preferred order
        for (int i = 0; i < 3 && jog_entries < 3; i++) {
            int axis_idx = axis_order[i];
            if (axis_idx < config->_axes->_numberAxis && 
                config->_axes->_axis[axis_idx] && 
                config->_axes->_axis[axis_idx]->_motors[0] && 
                config->_axes->_axis[axis_idx]->_motors[0]->isReal()) {
                
                char jog_text[10];
                snprintf(jog_text, sizeof(jog_text), "Jog %c", config->_axes->axisName(axis_idx));
                add_entry(_jogging_menu, NULL, NULL, jog_text);
                jog_entries++;
            }
        }
        
        // If no axes were added, fall back to defaults
        if (jog_entries == 0) {
            add_entry(_jogging_menu, NULL, NULL, "Jog X");
            add_entry(_jogging_menu, NULL, NULL, "Jog Y");
            add_entry(_jogging_menu, NULL, NULL, "Jog Z");
        }
    } else {
        // Fallback to default axes if config not ready
        add_entry(_jogging_menu, NULL, NULL, "Jog X");
        add_entry(_jogging_menu, NULL, NULL, "Jog Y");
        add_entry(_jogging_menu, NULL, NULL, "Jog Z");
    }

    // Files Menu
    add_entry(_files_menu, NULL, NULL, BACK_LABEL);

    // Settings Menu
    build_settings_menu();

    // : pre-populate the Next File Ordering submenu so it's
    // ready when the user enters it.
    build_next_file_ordering_menu();
    build_screensaver_menu();

    // Back buttons for settings submenus (only added once during build)
    add_entry(_config_menu, NULL, NULL, BACK_LABEL);
    add_entry(_firmware_menu, NULL, NULL, BACK_LABEL);

    // confirmation for factory reset
    add_entry(_confirm_menu, NULL, NULL, "Cancel Factory Reset");
    add_entry(_confirm_menu, NULL, NULL, "Confirm Factory Reset");
    
    // homing choice menu entries
    add_entry(_homing_choice_menu, NULL, NULL, BACK_LABEL);
    add_entry(_homing_choice_menu, NULL, NULL, "Run Homing");
    
    // Version Menu
    char bantam_ver_str[LIST_NAME_MAX_STR] = {"FW Version: "};
    strncat(bantam_ver_str, git_info_short, LIST_NAME_MAX_STR - 13);
    char config_ver_str[LIST_NAME_MAX_STR] = {"Config: "};
    strncat(config_ver_str, config->_meta.c_str(), LIST_NAME_MAX_STR - 9);
    char machine_name_str[LIST_NAME_MAX_STR];
    strncpy(machine_name_str, config->_name.c_str(), LIST_NAME_MAX_STR - 1);
    machine_name_str[LIST_NAME_MAX_STR - 1] = '\0';
    char board_name_str[LIST_NAME_MAX_STR];
    strncpy(board_name_str, config->_board.c_str(), LIST_NAME_MAX_STR - 1);
    board_name_str[LIST_NAME_MAX_STR - 1] = '\0';
    char wifi_mode_str[LIST_NAME_MAX_STR];
    switch (config->_wifiMode) {
        case -1: snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: -1 (user setting)"); break;
        case 0:  snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: 0 (Off)"); break;
        case 1:  snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: 1 (STA)"); break;
        case 2:  snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: 2 (AP)"); break;
        case 3:  snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: 3 (STA>AP)"); break;
        default: snprintf(wifi_mode_str, sizeof(wifi_mode_str), "Wi-Fi: %d", config->_wifiMode); break;
    }

    add_entry(_version_menu, NULL, NULL, BACK_LABEL);
    add_entry(_version_menu, NULL, NULL, bantam_ver_str);
    add_entry(_version_menu, NULL, NULL, machine_name_str);
    add_entry(_version_menu, NULL, NULL, config_ver_str);
    add_entry(_version_menu, NULL, NULL, board_name_str);
    add_entry(_version_menu, NULL, NULL, wifi_mode_str);

    // Post-run menu (Run Next entry is added dynamically; see rebuild_postrun_menu)
    add_entry(_postrun_menu, NULL, NULL, BACK_LABEL);
    add_entry(_postrun_menu, NULL, NULL, "Run Again"); // special handling to run just-finished file
}

// Populates _settings_menu entries only. Does not touch child submenu
// contents (file lists, confirm entries, etc). Safe to call after
// remove_entries(_settings_menu) for a targeted refresh.
void Menu::build_settings_menu() {
    try {
        _plotter_id = Pairing::MenuText::plotterIdLabel(Pairing::service().kid());
    } catch (...) {
        _plotter_id.clear();  // short of heap: the row is left out
    }
    add_entry(_settings_menu, NULL, NULL, BACK_LABEL);
    add_entry(_settings_menu, _version_menu, NULL, "Version");
    add_entry(_settings_menu, _jogging_menu, NULL, "Jog mode");
    // WiFi Status submenu — before toggle so user sees status first
    if (WebUI::wifi_config.isOn()) {
        add_entry(_settings_menu, _wifi_info_menu, NULL, kWifiStatusLabel);
        rebuild_wifi_status();
    }
    // WiFi toggle menu item
    // - Hidden when config enforces WiFi off (wifi_mode: 0)
    // - When config defers (wifi_mode: -1): user has full on/off control
    // - When config enforces a mode (1/2/3): user can turn off temporarily
    if (config->_wifiMode == -1) {
        // Read live radio state, not the persisted wifi_mode setting:
        // $Radio/State=OFF turns the radio off without touching the
        // setting, so wifi_mode->get() stays non-zero and the label
        // would lie. wifi_config.isOn() matches the source of truth
        // used everywhere else (and by the _wifiMode>0 branch below).
        if (WebUI::wifi_config.isOn()) {
            add_entry(_settings_menu, NULL, NULL, kWifiOffLabel);
        } else {
            add_entry(_settings_menu, NULL, NULL, kWifiOnLabel);
        }
    } else if (config->_wifiMode > 0) {
        if (WebUI::wifi_config.isOn()) {
            add_entry(_settings_menu, NULL, NULL, kWifiOffLabel);
        } else {
            add_entry(_settings_menu, NULL, NULL, kWifiRebootLabel);
        }
    }
    // : app control (the /api/v2 job routes: upload, start, pause, cancel)
    // is off until the operator turns it on here. Named like the WiFi toggle:
    // the label is the action. Not offered when the config forces WiFi off.
    if (config->_wifiMode != 0 && api_v2_enable != nullptr) {
        add_entry(_settings_menu, NULL, NULL, api_v2_enable->get() != 0 ? kAppControlOffLabel : kAppControlOnLabel);
    }
    // Pairing: manage the paired devices. The items open lists and confirms
    // (Protocol.cpp), so only "Paired devices" has a child menu. Not offered
    // when the config forces Wi-Fi off. "Pair new device" (the code flow)
    // needs the display and its buttons, so it is offered only when the
    // display driver was created.
    _access_row = nullptr;
    if (config->_wifiMode != 0) {
        // : the access mode, in Studio's words, as an inert status row.
        // Added at the longer label so refresh_access_row() rewrites it in
        // place; the real label is written straight after.
        if (add_entry(_settings_menu, NULL, NULL, Pairing::MenuText::accessLabel(true))) {
            for (ListNodeType* e = _settings_menu->head; e != nullptr; e = e->next) {
                _access_row = e;  // the row just added is the last one
            }
            refresh_access_row();
        }
        if (config->_oled != nullptr && config->_oled->isUsable()) {
            add_entry(_settings_menu, NULL, NULL, kPairNewDeviceLabel);
        }
        add_entry(_settings_menu, _paired_menu, NULL, kPairedDevicesLabel);
        add_entry(_settings_menu, NULL, NULL, kForgetAllLabel);
        add_entry(_settings_menu, NULL, NULL, kAllowOpenLabel);
    }
    // : completed-file marking toggle. Label reflects current state.
    if (completion_marking != nullptr && completion_marking->get() != 0) {
        add_entry(_settings_menu, NULL, NULL, "\xE2\x9C\x93" " Completed files: ON");
    } else {
        add_entry(_settings_menu, NULL, NULL, "\xE2\x9C\x93" " Completed files: OFF");
    }
    // : navigate into the Next File Ordering submenu. The double-
    // quotes around "Next File" signal that "Next File" is a feature
    // name (the upcoming Plot Next feature), making the entry less
    // ambiguous than plain "Next File Ordering".
    add_entry(_settings_menu, _next_file_ordering_menu, NULL,
              "\"Next File\" Ordering");
    add_entry(_settings_menu, _screensaver_menu, NULL, "Screensaver");
    if (config->getMachineType() == Machine::MachineType::EggBot ||
        config->getMachineType() == Machine::MachineType::WaterColorBot) {
        add_entry(_settings_menu, NULL, NULL, "Z Calibration Position");
    }
    add_entry(_settings_menu, _config_menu, NULL, "Update Config File");
    add_entry(_settings_menu, _firmware_menu, NULL, "Update Firmware");
    add_entry(_settings_menu, _confirm_menu, NULL, "Reset Factory Settings");
    // Re-link RSS feed if it was previously connected
    if (_rss_menu) {
        add_entry(_settings_menu, _rss_menu, NULL, "RSS Feed");
    }
}

// : populate the Next File Ordering submenu. The leading "✓ "
// (U+2713) on the chosen entry is the indicator; non-chosen entries
// get a 3-space pad to keep labels x-aligned with the chosen form.
//
// 3 spaces (not 2) because the OLED font is not fixed-width: the
// ✓ glyph at font slot 0x83 renders visibly wider than a single
// space, so two-space padding leaves a small but noticeable gap
// at the start of unchosen entries. Three spaces matches the
// chosen form's left edge on the actual hardware.
//
// Built at boot and from the public set_next_file_ordering_index()
// helper so a fresh rebuild reflects the current setting value.
void Menu::build_next_file_ordering_menu() {
    add_entry(_next_file_ordering_menu, NULL, NULL, BACK_LABEL);
    int8_t cur = (next_file_ordering != nullptr) ? next_file_ordering->get() : 0;

    add_entry(_next_file_ordering_menu, NULL, NULL,
              cur == 0 ? "\xE2\x9C\x93 Oldest" : "   Oldest");
    add_entry(_next_file_ordering_menu, NULL, NULL,
              cur == 1 ? "\xE2\x9C\x93 Newest" : "   Newest");
    add_entry(_next_file_ordering_menu, NULL, NULL,
              cur == 2 ? "\xE2\x9C\x93 A \xE2\x86\x92 Z"
                       : "   A \xE2\x86\x92 Z");
    add_entry(_next_file_ordering_menu, NULL, NULL,
              cur == 3 ? "\xE2\x9C\x93 Z \xE2\x86\x92 A"
                       : "   Z \xE2\x86\x92 A");
}

// : update the chosen-entry indicator in place after a tap. The
// in-place rewrite avoids the full rebuild_*-then-redraw flicker that
// would otherwise reset the user's selection cursor (see 's PR
//  for the same primitive applied to the toggle entry).
void Menu::set_next_file_ordering_index(int index) {
    if (index < 0 || index > 3) {
        // Defensive: callers should pass 0..3 only. Out-of-range is
        // a programming error; log and ignore.
        log_warn("set_next_file_ordering_index: out-of-range " << index);
        return;
    }
    if (next_file_ordering == nullptr) {
        log_warn("set_next_file_ordering_index: setting not initialized");
        return;
    }

    // 1. Persist the new value via EnumSetting using the WebUI string.
    static const char* const kWireStrings[4] = {
        "Oldest", "Newest", "A_to_Z", "Z_to_A",
    };
    next_file_ordering->setStringValue(const_cast<char*>(kWireStrings[index]));

    // 2. Walk the submenu's entries and rewrite each entry's
    //    display_name in place. Skip the BACK_LABEL entry (head).
    static const char* const kChosenLabels[4] = {
        "\xE2\x9C\x93 Oldest",
        "\xE2\x9C\x93 Newest",
        "\xE2\x9C\x93 A \xE2\x86\x92 Z",
        "\xE2\x9C\x93 Z \xE2\x86\x92 A",
    };
    // 3-space pad matches the chosen form's left edge on hardware;
    // see comment on build_next_file_ordering_menu() for why three
    // (and not two) spaces. Must stay in sync with the build helper
    // and with the strcmp targets in Protocol.cpp's settings-menu
    // dispatch.
    static const char* const kPadLabels[4] = {
        "   Oldest",
        "   Newest",
        "   A \xE2\x86\x92 Z",
        "   Z \xE2\x86\x92 A",
    };

    ListNodeType* node = _next_file_ordering_menu->head;
    if (node == nullptr) return;
    node = node->next;  // skip BACK
    for (int i = 0; i < 4 && node != nullptr; i++, node = node->next) {
        const char* new_label = (i == index) ? kChosenLabels[i] : kPadLabels[i];
        free(node->display_name);
        node->display_name = strdup(new_label);
    }

    // Re-sort the SD file index in place so a FOLLOW-mode menu reflects the new
    // ordering the next time the file list is shown. A fixed-sort build re-sorts
    // to the same order (harmless). This is an in-memory permutation, no disk I/O.
    if (sd_card_is_present()) {
        std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
        _sd_table.rebuildIndex(sdfiles::menuSortMode());
    }

    // 3. Repaint the menu only. Selection stays where the user
    //    tapped; no encoder-jump-to-top. refresh_display(true) drops
    //    any pending encoder rotation at entry (see ), so press-
    //    induced wobble pulses don't get applied as cursor motion.
    if (config && config->_oled) {
        config->_oled->refresh_display(true);
    }
}

// Formats a screensaver submenu label: a leading check mark for the chosen entry, or
// three spaces otherwise (the check glyph renders wider than one space on the OLED).
void Menu::format_screensaver_label(int index, bool chosen, char* out, size_t out_size) {
    snprintf(out, out_size, "%s%s", chosen ? "\xE2\x9C\x93 " : "   ",
             Screensaver::timeout_label(static_cast<Screensaver::Timeout>(index)));
}

// Back plus one entry per timeout value; the entry for the configured timeout is checked.
void Menu::build_screensaver_menu() {
    add_entry(_screensaver_menu, NULL, NULL, BACK_LABEL);
    int cur = static_cast<int>(Screensaver::configured_timeout());
    for (int i = 0; i < Screensaver::kTimeoutCount; i++) {
        char label[32];
        format_screensaver_label(i, i == cur, label, sizeof(label));
        add_entry(_screensaver_menu, NULL, NULL, label);
    }
}

int Menu::selected_screensaver_index() {
    if (_current_menu != _screensaver_menu) {
        return -1;
    }
    ListNodeType* node = _screensaver_menu->head;
    if (node == nullptr) {
        return -1;
    }
    node = node->next;  // skip Back
    for (int i = 0; i < Screensaver::kTimeoutCount && node != nullptr; i++, node = node->next) {
        if (node->selected) {
            return i;
        }
    }
    return -1;
}

void Menu::set_screensaver_timeout_index(int index) {
    if (index < 0 || index >= Screensaver::kTimeoutCount) {
        log_warn("set_screensaver_timeout_index: out-of-range " << index);
        return;
    }
    if (screensaver_timeout == nullptr) {
        log_warn("set_screensaver_timeout_index: setting not initialized");
        return;
    }

    screensaver_timeout->setStringValue(const_cast<char*>(Screensaver::timeout_wire(static_cast<Screensaver::Timeout>(index))));

    ListNodeType* node = _screensaver_menu->head;
    if (node == nullptr) {
        return;
    }
    node = node->next;  // skip Back
    for (int i = 0; i < Screensaver::kTimeoutCount && node != nullptr; i++, node = node->next) {
        char label[32];
        format_screensaver_label(i, i == index, label, sizeof(label));
        free(node->display_name);
        node->display_name = strdup(label);
    }

    if (config && config->_oled) {
        config->_oled->refresh_display(true);
    }
}

// Rebuilds only the settings menu entries, preserving file lists
// and all other menu state. Uses non-recursive remove_entries()
// which frees link nodes but not child submenus.
void Menu::rebuild_settings_menu() {
    _access_row = nullptr;  // freed by remove_entries
    remove_entries(_settings_menu);
    build_settings_menu();
}

void Menu::refresh_access_row() {
    static_assert(sizeof("Access: Open") <= sizeof("Access: Locked"), "the row is allocated at the Locked label");
    if (_access_row == nullptr || _access_row->display_name == nullptr) {
        return;
    }
    const char* want = Pairing::MenuText::accessLabel(Pairing::service().enforcing());
    if (strcmp(_access_row->display_name, want) != 0) {
        strcpy(_access_row->display_name, want);
    }
}

// Pairing menus. The rows come from the Service's public list(); the menu
// never holds a key. Each row is built together with its device ID, all in
// staging, and swapped in only once every row exists: a failed allocation
// leaves the previous menu, IDs and labels as they were, so a shown row can
// never target another device. (list() takes only the Service's _state,
// which the poller never takes, so calling it with the poller suspended is
// safe.)
bool Menu::open_paired_menu() {
    std::vector<std::string> ids, labels;
    try {
        const auto devices = Pairing::service().list();
        ids.reserve(devices.size());
        labels.reserve(devices.size());
        for (const auto& d : devices) {
            labels.push_back(Pairing::MenuText::deviceLabel(d.name, d.clientId));
            ids.push_back(d.clientId);
        }
    } catch (const std::bad_alloc&) {
        log_error("Paired devices: out of memory");
        return false;
    }
    ListType staged {};
    bool     ok = add_entry(&staged, NULL, NULL, BACK_LABEL);
    for (size_t i = 0; ok && i < labels.size(); ++i) {
        ok = add_entry(&staged, NULL, NULL, labels[i].c_str());
    }
    if (ok && ids.empty()) {
        ok = add_entry(&staged, NULL, NULL, "No paired devices");
    }
    if (!ok) {
        remove_entries(&staged);
        log_error("Paired devices: out of memory");
        return false;
    }
    // Commit: nothing below allocates or throws.
    remove_entries(_paired_menu);
    _paired_menu->head        = staged.head;
    _paired_menu->active_head = staged.active_head;
    _paired_ids.swap(ids);
    _paired_labels.swap(labels);
    _current_menu = _paired_menu;
    if (config->_oled) {
        config->_oled->refresh_display();
    }
    return true;
}

int Menu::paired_selected_index() {
    if (_current_menu != _paired_menu) {
        return -1;
    }
    int idx = -1;  // the Back row is position 0
    for (ListNodeType* e = _paired_menu->head; e != nullptr; e = e->next, ++idx) {
        if (e->selected) {
            return (idx >= 0 && idx < (int)_paired_ids.size()) ? idx : -1;
        }
    }
    return -1;
}

// The rows, the title and the target are all built in staging first (final
// fix wave A4, as open_paired_menu): if any allocation fails, the screen
// keeps the current menu and shows a popup, and never switches to an empty
// or partial confirmation. Cancel is the first row, so it is the row
// selected when the confirm opens.
void Menu::open_pair_confirm(PairAction action, int deviceIndex) {
    if (action == PairAction::None) {
        return;
    }
    if (action == PairAction::ForgetOne && (deviceIndex < 0 || deviceIndex >= (int)_paired_ids.size())) {
        return;
    }
    std::string target;
    char        title[sizeof(_pair_confirm_menu->title)] = {};
    ListType    staged {};
    bool        ok = add_entry(&staged, NULL, NULL, kPairCancelLabel);
    try {
        switch (action) {
            case PairAction::ForgetOne:
                target = _paired_ids[deviceIndex];
                // : the name (deviceLabel, up to 20 characters) on its
                // own inert row, so the title does not cut it short.
                snprintf(title, sizeof(title), "%s", Pairing::MenuText::kForgetTitle);
                ok = ok && add_entry(&staged, NULL, NULL, _paired_labels[deviceIndex].c_str());
                ok = ok && add_entry(&staged, NULL, NULL, kPairForgetConfirmLabel);
                break;
            case PairAction::ForgetAll:
                snprintf(title, sizeof(title), "%s", "Forget all devices?");
                ok = ok && add_entry(&staged, NULL, NULL, kPairForgetAllConfirm);
                break;
            case PairAction::AllowOpen:
                snprintf(title, sizeof(title), "%s", "Allow open access?");
                // "Any device on the network will control this machine.
                // Continue?", wrapped by hand to the 126 px row width; the
                // rows are inert. Matches Studio's copy .
                ok = ok && add_entry(&staged, NULL, NULL, "Any device on the");
                ok = ok && add_entry(&staged, NULL, NULL, "network will control");
                ok = ok && add_entry(&staged, NULL, NULL, "this machine.");
                ok = ok && add_entry(&staged, NULL, NULL, "Continue?");
                ok = ok && add_entry(&staged, NULL, NULL, kPairAllowOpenConfirm);
                break;
            case PairAction::None:
                break;
        }
    } catch (const std::bad_alloc&) {
        ok = false;
    }
    if (!ok) {
        remove_entries(&staged);
        log_error("Pairing confirm: out of memory");
        if (config->_oled) {
            try {
                config->_oled->popup_msg("Out of memory");
            } catch (...) {}  // best effort
        }
        return;
    }
    // Commit: nothing below allocates or throws.
    remove_entries(_pair_confirm_menu);
    _pair_confirm_menu->head        = staged.head;
    _pair_confirm_menu->active_head = staged.active_head;
    memcpy(_pair_confirm_menu->title, title, sizeof(title));
    _pair_target_id.swap(target);
    _pair_action               = action;
    _pair_confirm_menu->parent = (action == PairAction::ForgetOne) ? _paired_menu : _settings_menu;
    _current_menu              = _pair_confirm_menu;
    if (config->_oled) {
        config->_oled->refresh_display();
    }
}

PairConfirmRow Menu::pair_confirm_selected_row() {
    if (_current_menu != _pair_confirm_menu) {
        return PairConfirmRow::None;
    }
    for (ListNodeType* e = _pair_confirm_menu->head; e != nullptr; e = e->next) {
        if (e->selected) {
            if (e == _pair_confirm_menu->head) {
                return PairConfirmRow::Cancel;
            }
            return e->next == nullptr ? PairConfirmRow::Action : PairConfirmRow::Text;
        }
    }
    return PairConfirmRow::None;
}

void Menu::close_pair_confirm() {
    const bool toList = (_pair_action == PairAction::ForgetOne);
    _pair_action      = PairAction::None;
    _pair_target_id.clear();
    // Back to the paired list, rebuilt (the forgotten device is gone); if it
    // cannot be rebuilt, to Settings rather than to a stale list.
    if (!toList || !open_paired_menu()) {
        _current_menu = _settings_menu;
        if (config->_oled) {
            config->_oled->refresh_display();
        }
    }
}

// ---- "Pair new device" ----
// Lock order and threading: see Menu.h (is_pair_window_menu). Nothing here
// logs the code or the client name.

namespace {

// The rows of the pair screen own a LIST_NAME_MAX_STR buffer each, so a
// countdown rewrites their text in place without allocating.
void copyPairRowText(char* dst, const std::string& src) {
    size_t n = src.size() < LIST_NAME_MAX_STR - 1 ? src.size() : LIST_NAME_MAX_STR - 1;
    // Never split a UTF-8 sequence.
    while (n > 0 && n < src.size() && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) {
        --n;
    }
    memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

}  // namespace

bool Menu::pair_tick() {
    std::unique_lock<std::mutex> lock(_pair_lock, std::try_to_lock);
    if (!lock.owns_lock() || !is_pair_window_menu()) {
        return false;  // a press holds it, or it has left the screen
    }
    pair_read();
    pair_show();
    return Pairing::MenuText::pairKeepsAwake(_pair_view, _pair_outcome);
}

void Menu::pair_read() {
    const uint64_t now  = Pairing::nowMs();
    const bool     want = !_pair_outcome.present;
    bool           got  = false;
    try {
        // view first: takeOutcome does not apply deadlines.
        Pairing::service().withBook([&](Pairing::FlowBook& b) {
            _pair_view = b.code.view(now);
            if (want) {
                got = b.code.takeOutcome(_pair_outcome.state, _pair_outcome.reason, _pair_outcome.clientName);
            }
        });
    } catch (...) {
        // Short of heap: keep the last view; the next tick tries again.
    }
    if (want) {
        _pair_outcome.present = got;
    }
}

void Menu::pair_show() {
    try {
        Pairing::MenuText::pairScreen(_pair_view, _pair_outcome, _pair_screen);
    } catch (...) {
        return;  // short of heap: keep what is shown (and its id)
    }
    show_pair_screen(_pair_screen);
    _pair_shown_id = _pair_view.sessionId;
}

void Menu::open_pair_window_menu() {
    _sd_browse_active         = false;  // also reached from a file list (auto-show)
    _pair_window_menu->parent = _settings_menu;
    _pair_roles.clear();                  // rebuild: the default row is selected
    _pair_window_menu->title[0] = '\0';  // and the header is drawn
    _current_menu               = _pair_window_menu;
    pair_show();
}

void Menu::close_pair_window_menu() {
    std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());
    _current_menu = _settings_menu;
    remove_entries(_pair_window_menu);
    _pair_roles.clear();
    if (config->_oled) {
        config->_oled->refresh_display();
    }
}

void Menu::show_pair_screen(const Pairing::MenuText::Screen& s) {
    // The menu draw (show_menu) holds this lock while it reads the rows.
    std::lock_guard<std::recursive_mutex> lk(_sd_table.mutex());

    bool redrawAll  = false;
    bool redrawRows = false;

    char title[sizeof(_pair_window_menu->title)];
    {
        size_t n = s.title.size() < sizeof(title) - 1 ? s.title.size() : sizeof(title) - 1;
        memcpy(title, s.title.data(), n);
        title[n] = '\0';
    }
    if (strcmp(title, _pair_window_menu->title) != 0) {
        memcpy(_pair_window_menu->title, title, sizeof(title));
        redrawAll = true;
    }

    bool same = s.rows.size() == _pair_roles.size();
    for (size_t i = 0; same && i < s.rows.size(); ++i) {
        same = s.rows[i].role == _pair_roles[i];
    }
    if (same) {
        // Same roles: rewrite the texts in place and keep the selection.
        char                  buf[LIST_NAME_MAX_STR];
        ListNodeType*         node = _pair_window_menu->head;
        for (size_t i = 0; i < s.rows.size() && node != nullptr; ++i, node = node->next) {
            copyPairRowText(buf, s.rows[i].text);
            if (strcmp(buf, node->display_name) != 0) {
                memcpy(node->display_name, buf, strlen(buf) + 1);
                redrawRows = true;
            }
        }
    } else {
        remove_entries(_pair_window_menu);
        _pair_roles.clear();
        bool ok = true;
        for (size_t i = 0; ok && i < s.rows.size(); ++i) {
            ok = add_entry(_pair_window_menu, NULL, NULL, "");
            if (!ok) {
                break;
            }
            ListNodeType* tail = _pair_window_menu->head;
            while (tail->next != nullptr) {
                tail = tail->next;
            }
            char* text = static_cast<char*>(malloc(LIST_NAME_MAX_STR));
            if (text == nullptr) {
                ok = false;
                break;
            }
            free(tail->display_name);
            tail->display_name = text;
            copyPairRowText(text, s.rows[i].text);
        }
        if (ok) {
            try {
                for (const auto& row : s.rows) {
                    _pair_roles.push_back(row.role);
                }
            } catch (...) {
                ok = false;
            }
        }
        // Logged once per failing streak: the rebuild is retried every tick,
        // and a warning per tick would flood the log while heap stays short.
        static bool lowMemLogged = false;
        if (!ok) {
            // Short of heap: show nothing selectable rather than rows whose
            // roles are unknown. The next tick tries again.
            if (!lowMemLogged) {
                log_warn("Pairing: low memory building the pair screen");
                lowMemLogged = true;
            }
            remove_entries(_pair_window_menu);
            _pair_roles.clear();
        } else {
            lowMemLogged = false;
            // Select the default row and scroll it into the 4-row window.
            ListNodeType* node = _pair_window_menu->head;
            for (size_t i = 0; node != nullptr; ++i, node = node->next) {
                node->selected = (i == s.defaultRow);
            }
            _pair_window_menu->active_head = _pair_window_menu->head;
            for (size_t i = 0; i + 3 < s.defaultRow && _pair_window_menu->active_head != nullptr; ++i) {
                _pair_window_menu->active_head = _pair_window_menu->active_head->next;
            }
        }
        redrawAll = true;
    }

    if (!is_pair_window_menu() || config->_oled == nullptr) {
        return;
    }
    if (redrawAll) {
        config->_oled->refresh_display();  // the header carries the title
    } else if (redrawRows) {
        config->_oled->refresh_display(true);
    }
}

int Menu::pair_selected_role() {
    if (_current_menu != _pair_window_menu) {
        return -1;
    }
    size_t idx = 0;
    for (ListNodeType* e = _pair_window_menu->head; e != nullptr; e = e->next, ++idx) {
        if (e->selected) {
            return idx < _pair_roles.size() ? static_cast<int>(_pair_roles[idx]) : -1;
        }
    }
    return -1;
}

void Menu::rebuild_wifi_status() {
    remove_entries(_wifi_info_menu);
    add_entry(_wifi_info_menu, NULL, NULL, BACK_LABEL);

    // Radio off (explicit $Radio/State=OFF, or a failed bring-up that fell
    // through to the wifi_off path). Render the off state explicitly rather
    // than early-returning, which would leave whatever the menu rendered
    // last (often a stale "Connected" body) on screen. See issue.
    if (!WebUI::wifi_config.isOn()) {
        strcpy(_wifi_info_menu->title, "Wi-Fi: Disabled");
        add_entry(_wifi_info_menu, NULL, NULL, "Radio is off");
        return;
    }

    char buf[LIST_NAME_MAX_STR];
    bool sta_connected = WebUI::WiFiConfig::sta_got_ip();
    wifi_mode_t wm = WiFi.getMode();
    int configured_mode = WebUI::wifi_mode->get();

    if (sta_connected) {
        // STA connected (either pure STA or STA>AP that succeeded)
        strcpy(_wifi_info_menu->title, "Wi-Fi Status: Connected");
        add_entry(_wifi_info_menu, NULL, NULL, "Connected to network:");
        add_entry(_wifi_info_menu, NULL, NULL, WiFi.SSID().c_str());
        snprintf(buf, sizeof(buf), "IP: %s", IP_string(WiFi.localIP()).c_str());
        add_entry(_wifi_info_menu, NULL, NULL, buf);
    } else if (wm == WIFI_MODE_AP || wm == WIFI_MODE_APSTA) {
        // Running as AP — intentional or fallback?
        strcpy(_wifi_info_menu->title, "Wi-Fi Status: Hotspot");
        if (configured_mode == WebUI::WiFiFallback) {
            add_entry(_wifi_info_menu, NULL, NULL, "Hotspot (fallback mode):");
        } else {
            add_entry(_wifi_info_menu, NULL, NULL, "Wi-Fi Hotspot:");
        }
        add_entry(_wifi_info_menu, NULL, NULL, WebUI::wifi_ap_ssid->get());
        snprintf(buf, sizeof(buf), "Pass: %s", WebUI::wifi_ap_password->get());
        add_entry(_wifi_info_menu, NULL, NULL, buf);
        snprintf(buf, sizeof(buf), "IP: %s", IP_string(WiFi.softAPIP()).c_str());
        add_entry(_wifi_info_menu, NULL, NULL, buf);
    } else {
        // STA mode, not connected
        strcpy(_wifi_info_menu->title, "Wi-Fi: Not connected");
        add_entry(_wifi_info_menu, NULL, NULL, "Not connected");
        add_entry(_wifi_info_menu, NULL, NULL, WebUI::wifi_sta_ssid->get());
        add_entry(_wifi_info_menu, NULL, NULL, "IP: <not connected>");
    }

    snprintf(buf, sizeof(buf), "Host: %s", WebUI::wifi_hostname->get());
    add_entry(_wifi_info_menu, NULL, NULL, buf);

    // : the plotter ID, to compare with the Plotter ID Studio shows.
    // Left out when there is no usable device key. Cached (_plotter_id):
    // this also runs on the polling task.
    if (!_plotter_id.empty()) {
        add_entry(_wifi_info_menu, NULL, NULL, _plotter_id.c_str());
    }
}

// Rebuilds the menu system (e.g., after machine type is determined)
void Menu::rebuild(void) {
    // If currently in any menu tree with dynamic directories, reset to main menu before destroying them
    if (is_in_files_hierarchy() ||
        is_firmware_menu() || is_descendant_of(_current_menu, _firmware_menu) ||
        is_config_menu() || is_descendant_of(_current_menu, _config_menu)) {
        _current_menu = _main_menu;
    }

    // The pairing menus are emptied below
    if (_current_menu == _paired_menu || _current_menu == _pair_confirm_menu || _current_menu == _pair_window_menu) {
        _current_menu = _main_menu;
    }

    // Clear all existing menu entries first
    remove_entries(_main_menu);
    remove_entries_recursive(_files_menu);     // Use recursive to free dynamic directory menus
    remove_entries(_jogging_menu);
    _access_row = nullptr;  // freed by remove_entries
    remove_entries(_settings_menu);
    remove_entries(_version_menu);
    remove_entries(_run_menu);
    remove_entries(_postrun_menu);
    remove_entries_recursive(_firmware_menu);  // Use recursive to free dynamic directory menus
    remove_entries_recursive(_config_menu);    // Use recursive to free dynamic directory menus
    remove_entries(_confirm_menu);
    remove_entries(_homing_choice_menu);
    remove_entries(_wifi_info_menu);
    remove_entries(_next_file_ordering_menu);  // 
    remove_entries(_screensaver_menu);
    remove_entries(_paired_menu);
    remove_entries(_pair_confirm_menu);
    remove_entries(_pair_window_menu);
    _pair_roles.clear();  // the rows are gone: the next show rebuilds them

    // Rebuild the menu structure with current config
    build();
}

// Updates the current menu selection
void Menu::update_selection(int max_active_entries, int enc_diff) {

    ListNodeType *entry = _current_menu->head;  // Start at the top of the active menu
    ListNodeType *active_tail;

    // Lock out scrolling during operation
    if (sys.state != State::Idle) {
        return;
    }
    
    while (entry) {
        
        // Found selected entry and we have scrolled
        if (entry->selected && (enc_diff != 0)) {

            // Adjust menu selection and active window as needed
            if (enc_diff > 0 && entry->next != NULL) {        // Forwards until hit tail
                entry->next->selected = true;
                entry->selected = false;
                active_tail = get_active_tail(_current_menu, max_active_entries);
                if (active_tail->next && active_tail->next->selected) {  // Shift the window once scroll past max entries
                    _current_menu->active_head = _current_menu->active_head->next;
                }

            } else if (enc_diff < 0 && entry->prev != NULL) { // Backwards until hit head
                entry->prev->selected = true;
                entry->selected = false;
                if (_current_menu->active_head->prev && _current_menu->active_head->prev->selected) {  // Shift the window once scroll past max entries
                    _current_menu->active_head = _current_menu->active_head->prev;
                }
            }
            break;

        // No update or operation in progress, set current selection entry
        } else if (entry->selected) {
            break;
        }
        entry = entry->next;      
    }
}

// Returns true if the menu occupies the full width of the screen
bool Menu::is_full_width() {
//    return (_current_menu == _files_menu || _current_menu == _rss_menu || 
//            _current_menu == _settings_menu ||_current_menu == _version_menu);
    //return !(_current_menu == _main_menu || _current_menu == _jogging_menu);
    return !(_current_menu == _jogging_menu); // only show DRO alongside jogging at this point
}
