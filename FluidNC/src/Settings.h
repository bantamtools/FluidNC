#pragma once

#include "WebUI/JSONEncoder.h"
#include "WebUI/Authentication.h"
#include "Report.h"  // info_channel
#include "GCode.h"   // CoordIndex

#include <map>
#include <nvs.h>
#include "Pairing/ResetRules.h"
#include "JobRecord.h"       // JobRec::SlotClaim, JobRec::SlotWho
#include "SlotClassRules.h"  // SlotClass::Decision

// Initialize the configuration subsystem
void settings_init();

// Define settings restore bitflags.
enum SettingsRestore {
    Defaults     = bitnum_to_mask(0),
    Parameters   = bitnum_to_mask(1),
    StartupLines = bitnum_to_mask(2),
    // BuildInfo = bitnum_to_mask(3), // Obsolete
    Wifi = bitnum_to_mask(4),
    All  = 0xff,
};

// Restore subsets of settings to default values
// A restore from a non-local channel (channelIsLocal false) skips local-only
// words (Pairing::ResetRules).
// False when a coordinate offset reset (SettingsRestore::Parameters) was not
// persisted (logged); everything else is still reset.
bool settings_restore(uint8_t restore_flag, bool channelIsLocal);

// This abstract class defines the generic interface that
// is used to set and get values for all settings independent
// of their underlying data type.  The values are always
// represented as human-readable strings.  This generic
// interface is used for managing settings via the user interface.

// Derived classes implement these generic functions for different
// kinds of data.  Code that accesses settings should use only these
// generic functions and should not use derived classes directly.

enum {
    NO_AXIS = 255,
};
typedef enum : uint8_t {
    GRBL = 1,  // Classic GRBL settings like $100
    EXTENDED,  // Settings added by early versions of Grbl_Esp32
    WEBSET,    // Settings for ESP3D_WebUI, stored in NVS
    PIN,       // Pin settings
    GRBLCMD,   // Non-persistent GRBL commands like $H
    WEBCMD,    // ESP3D_WebUI commands that are not directly settings
} type_t;

typedef enum : uint8_t {
    WG,  // Readable and writable as guest
    WU,  // Readable and writable as user and admin
    WA,  // Readable as user and admin, writable as admin
} permissions_t;

typedef uint8_t axis_t;

class Word {
protected:
    const char*   _description;
    const char*   _grblName;
    const char*   _fullName;
    type_t        _type;
    permissions_t _permissions;
    bool          _localOnly = false;

public:
    Word(type_t type, permissions_t permissions, const char* description, const char* grblName, const char* fullName);
    type_t        getType() { return _type; }
    permissions_t getPermissions() { return _permissions; }
    const char*   getName() { return _fullName; }
    const char*   getGrblName() { return _grblName; }
    const char*   getDescription() { return _description; }

    // Mark this setting or command as writable only from a local channel (USB or UART).
    Word* setLocalOnly() {
        _localOnly = true;
        return this;
    }
    bool isLocalOnly() const { return _localOnly; }
};

// How a dispatched line meets the operation slot (spec 2.2). `held` is a claim the caller
// already holds (a macro's, or the enclosing command's): the line runs under it and makes none.
// Otherwise a line that must claim takes one for `who`. A line a job reads from its own file
// (jobFileLine) never claims.
struct SlotContext {
    const JobRec::SlotClaim* held = nullptr;
    JobRec::SlotWho          who;
    bool                     jobFileLine = false;
    static SlotContext       forChannel(Channel& ch);  // job file, macro, or channel(ch, gen)
    static SlotContext       forRequest();             // an HTTP request ([ESP] over /command)
    static SlotContext       under(const JobRec::SlotClaim& c);
};

// A command action that sees the claim its line runs under, to hand on (nested dispatch).
using ClaimedAction = Error (*)(char*, WebUI::AuthenticationLevel, Channel&, const JobRec::SlotClaim&);

class Command : public Word {
protected:
    bool (*_cmdChecker)();
    const SlotClass::Entry* _slotEntry;  // SlotClass::find(fullName); null: fail-safe Change

public:
    // Command::List is a vector of all commands,
    // so common code can enumerate them.
    static std::vector<Command*> List;

    ~Command() {}
    Command(const char* description, type_t type, permissions_t permissions, const char* grblName, const char* fullName, bool (*cmdChecker)());

    // The default implementation of addWebui() does nothing.
    // Derived classes may override it to do something.
    virtual void addWebui(WebUI::JSONencoder*) {};

    // The command's class for the operation slot, with or without a value (spec 2.5).
    SlotClass::Decision slotDecision(bool hasValue) const { return SlotClass::ofCommand(_slotEntry, hasValue); }

    virtual Error action(char* value, WebUI::AuthenticationLevel auth_level, Channel& out, const JobRec::SlotClaim& claim) = 0;
};

class Setting : public Word {
private:
protected:
    // group_t _group;
    axis_t _axis = NO_AXIS;

    bool (*_checker)(char*);
    const char* _keyName;

public:
    static nvs_handle _handle;
    static void       init();

    // Setting::List is a vector of all settings,
    // so common code can enumerate them.
    static std::vector<Setting*> List;

    Error check(char* s);

    static Error report_nvs_stats(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
        nvs_stats_t stats;
        if (esp_err_t err = nvs_get_stats(NULL, &stats)) {
            return Error::NvsGetStatsFailed;
        }

        log_info("NVS Used:" << stats.used_entries << " Free:" << stats.free_entries << " Total:" << stats.total_entries);
#if 0  // The SDK we use does not have this yet
        nvs_iterator_t it = nvs_entry_find(NULL, NULL, NVS_TYPE_ANY);
        while (it != NULL) {
            nvs_entry_info_t info;
            nvs_entry_info(it, &info);
            it = nvs_entry_next(it);
            log_info("namespace:"<<info.namespace_name<<" key:"<<info.key<<" type:"<< info.type);
        }
#endif
        return Error::Ok;
    }

    static Error eraseNVS(const char* value, WebUI::AuthenticationLevel auth_level, Channel& out) {
        // The namespace holds local-only words (App Control), so only a local
        // channel may erase it.
        switch (Pairing::ResetRules::eraseChecked(
            out.isLocal(), []() { return nvs_erase_all(_handle) == ESP_OK; }, []() { return nvs_commit(_handle) == ESP_OK; })) {
            case Pairing::ResetRules::EraseResult::Refused:
                log_error_to(out, "Settings/Erase can be run only at the machine or over USB.");
                return Error::AuthenticationFailed;
            case Pairing::ResetRules::EraseResult::Failed:
                log_error_to(out, "Settings/Erase failed");
                return Error::NvsSetFailed;
            default:
                return Error::Ok;
        }
    }

    ~Setting() {}
    // Setting(const char *description, group_t group, const char * grblName, const char* fullName, bool (*checker)(char *));
    Setting(const char* description, type_t type, permissions_t permissions, const char* grblName, const char* fullName, bool (*checker)(char*));
    axis_t getAxis() { return _axis; }
    void   setAxis(axis_t axis) { _axis = axis; }

    // load() reads the backing store to get the current
    // value of the setting.  This could be slow so it
    // should be done infrequently, typically once at startup.
    virtual void load() {};
    virtual void setDefault() {};

    // The default implementation of addWebui() does nothing.
    // Derived classes may override it to do something.
    virtual void addWebui(WebUI::JSONencoder*) {};

    virtual Error       setStringValue(char* value) = 0;
    virtual const char* getStringValue()            = 0;
    virtual const char* getCompatibleValue() { return getStringValue(); }
    virtual const char* getDefaultString() = 0;
};

class IntSetting : public Setting {
private:
    int32_t _defaultValue;
    int32_t _currentValue;
    int32_t _storedValue;
    int32_t _minValue;
    int32_t _maxValue;
    bool    _currentIsNvm;

public:
    IntSetting(const char*   description,
               type_t        type,
               permissions_t permissions,
               const char*   grblName,
               const char*   name,
               int32_t       defVal,
               int32_t       minVal,
               int32_t       maxVal,
               bool (*checker)(char*),
               bool currentIsNvm = false);

    IntSetting(type_t        type,
               permissions_t permissions,
               const char*   grblName,
               const char*   name,
               int32_t       defVal,
               int32_t       minVal,
               int32_t       maxVal,
               bool (*checker)(char*) = NULL,
               bool currentIsNvm      = false) :
        IntSetting(NULL, type, permissions, grblName, name, defVal, minVal, maxVal, checker, currentIsNvm) {}

    void        load();
    void        setDefault();
    void        addWebui(WebUI::JSONencoder*);
    Error       setStringValue(char* value);
    const char* getStringValue();
    const char* getDefaultString();

    int32_t get() { return _currentValue; }
};

// What Coordinates::load found in NVS.
enum class CoordsRead {
    Ok,         // a blob of exactly MAX_N_AXIS floats
    Missing,    // no blob under this name
    WrongSize,  // a blob of another size (logged)
    Error,      // the read failed; what is stored is unknown
};

class Coordinates {
private:
    float       _currentValue[MAX_N_AXIS];
    // The last value read from or successfully written to NVS. A save is
    // skipped only when it matches this, so a failed write is retried.
    float       _storedValue[MAX_N_AXIS];
    bool        _storedValid;
    bool        _saveFailureLogged;  // one log per run of failed saves
    // The last load() was a read error: what is stored is unknown, and RAM
    // holds zeros. set() re-reads before it writes (final fix wave A7).
    bool        _unread;
    const char* _name;

public:
    Coordinates(const char* name) :
        _currentValue {}, _storedValue {}, _storedValid(false), _saveFailureLogged(false), _unread(false), _name(name) {}

    const char* getName() { return _name; }
    // Takes the stored value only from a blob of exactly MAX_N_AXIS floats;
    // otherwise the value is all zeros. Writes nothing. readErr, when given,
    // receives the nvs_get_blob result.
    CoordsRead  load(esp_err_t* readErr = nullptr);
    // False when the zeros were not persisted (see set).
    bool        setDefault() {
        float zeros[MAX_N_AXIS] = {
            0.0,
        };
        return set(zeros);
    };
    // Copy the value to an array
    void get(float* value) { memcpy(value, _currentValue, sizeof(_currentValue)); }
    // Return a pointer to the array
    const float* get() { return _currentValue; }
    // The value takes effect in RAM whatever happens to the NVS write; false
    // when that write failed (already logged). `axes` (a bit per axis) names
    // the axes the caller changed; the others hold what get() gave. After a
    // boot read error the stored offset is re-read first: if that read works,
    // the axes not named take their stored values, and the merged value is
    // written; if it still fails, the value applies in RAM only and nothing
    // is written (false). Callers read the applied value back with get().
    bool         set(float* value, size_t axes = ~size_t(0));
};

extern Coordinates* coords[CoordIndex::End];

// The NVS calls behind Coordinates::load and ::set (one blob of n floats under
// the coordinate system's name), with nvs_get_blob / nvs_set_blob results.
// Device: Settings.cpp; env:pausesim: a fake in hostsim/host_protocol.cpp.
esp_err_t coords_read_blob(const char* name, void* out, size_t* len);
esp_err_t coords_persist_blob(const char* name, const float* value, size_t n);

// Boot: loads each of the n coordinate systems and writes the default zeros
// only where the key is missing or the blob is the wrong size. After a read
// error the zeros apply in RAM for this session and nothing is written, so a
// stored offset that could not be read survives; all such errors share one
// log line.
void coords_load_at_boot(Coordinates* const* list, size_t n);

// $RST=# and the factory reset: every coordinate system to zeros. False when
// any of them was not persisted (each one is still tried, and is zero in RAM).
bool coords_reset_all(Coordinates* const* list, size_t n);

class StringSetting : public Setting {
private:
    std::string _defaultValue;
    std::string _currentValue;
    std::string _storedValue;
    int         _minLength;
    int         _maxLength;
    void        _setStoredValue(const char* s);

public:
    StringSetting(const char*   description,
                  type_t        type,
                  permissions_t permissions,
                  const char*   grblName,
                  const char*   name,
                  const char*   defVal,
                  int           min,
                  int           max,
                  bool (*checker)(char*));

    StringSetting(
        type_t type, permissions_t permissions, const char* grblName, const char* name, const char* defVal, bool (*checker)(char*) = NULL) :
        StringSetting(NULL, type, permissions, grblName, name, defVal, 0, 0, checker) {};

    void        load();
    void        setDefault();
    void        addWebui(WebUI::JSONencoder*);
    Error       setStringValue(char* value);
    const char* getStringValue();
    const char* getDefaultString();

    const char* get() { return _currentValue.c_str(); }
};
struct cmp_str {
    bool operator()(char const* a, char const* b) const { return strcasecmp(a, b) < 0; }
};
typedef std::map<const char*, int8_t, cmp_str> enum_opt_t;

class EnumSetting : public Setting {
private:
    int8_t                                  _defaultValue;
    int8_t                                  _storedValue;
    int8_t                                  _currentValue;
    std::map<const char*, int8_t, cmp_str>* _options;
    const char*                             enumToString(int8_t value);

public:
    EnumSetting(const char*   description,
                type_t        type,
                permissions_t permissions,
                const char*   grblName,
                const char*   name,
                int8_t        defVal,
                enum_opt_t*   opts,
                bool (*checker)(char*));

    EnumSetting(type_t        type,
                permissions_t permissions,
                const char*   grblName,
                const char*   name,
                int8_t        defVal,
                enum_opt_t*   opts,
                bool (*checker)(char*) = NULL) :
        EnumSetting(NULL, type, permissions, grblName, name, defVal, opts, checker) {}

    void        load();
    void        setDefault();
    void        addWebui(WebUI::JSONencoder*);
    Error       setStringValue(char* value);
    const char* getStringValue();
    const char* getDefaultString();
    void        showList();

    int8_t get() { return _currentValue; }
};

extern bool notIdleOrJog();
extern bool notIdleOrAlarm();
extern bool anyState();
extern bool cycleOrHold();

class IPaddrSetting : public Setting {
private:
    uint32_t _defaultValue;
    uint32_t _currentValue;
    uint32_t _storedValue;

public:
    IPaddrSetting(const char*   description,
                  type_t        type,
                  permissions_t permissions,
                  const char*   grblName,
                  const char*   name,
                  uint32_t      defVal,
                  bool (*checker)(char*));
    IPaddrSetting(const char*   description,
                  type_t        type,
                  permissions_t permissions,
                  const char*   grblName,
                  const char*   name,
                  const char*   defVal,
                  bool (*checker)(char*));

    void        load();
    void        setDefault();
    void        addWebui(WebUI::JSONencoder*);
    Error       setStringValue(char* value);
    const char* getStringValue();
    const char* getDefaultString();

    uint32_t get() { return _currentValue; }
};

class WebCommand : public Command {
private:
    Error (*_action)(char*, WebUI::AuthenticationLevel, Channel& out) = nullptr;
    ClaimedAction _claimedAction = nullptr;
    const char*   password;

public:
    WebCommand(const char*   description,
               type_t        type,
               permissions_t permissions,
               const char*   grblName,
               const char*   name,
               Error (*action)(char*, WebUI::AuthenticationLevel, Channel& out),
               bool (*cmdChecker)() = notIdleOrAlarm) :
        Command(description, type, permissions, grblName, name, cmdChecker),
        _action(action) {}
    WebCommand(const char*   description,
               type_t        type,
               permissions_t permissions,
               const char*   grblName,
               const char*   name,
               ClaimedAction action,
               bool (*cmdChecker)() = notIdleOrAlarm) :
        Command(description, type, permissions, grblName, name, cmdChecker),
        _claimedAction(action) {}

    Error action(char* value, WebUI::AuthenticationLevel auth_level, Channel& out, const JobRec::SlotClaim& claim) override;
};

class UserCommand : public Command {
private:
    Error (*_action)(const char*, WebUI::AuthenticationLevel, Channel&) = nullptr;
    Error (*_claimedAction)(const char*, WebUI::AuthenticationLevel, Channel&, const JobRec::SlotClaim&) = nullptr;

public:
    UserCommand(const char* grblName,
                const char* name,
                Error (*action)(const char*, WebUI::AuthenticationLevel, Channel&),
                bool (*cmdChecker)(),
                permissions_t auth = WG) :
        Command(NULL, GRBLCMD, auth, grblName, name, cmdChecker),
        _action(action) {}
    UserCommand(const char* grblName,
                const char* name,
                Error (*action)(const char*, WebUI::AuthenticationLevel, Channel&, const JobRec::SlotClaim&),
                bool (*cmdChecker)(),
                permissions_t auth = WG) :
        Command(NULL, GRBLCMD, auth, grblName, name, cmdChecker),
        _claimedAction(action) {}

    Error action(char* value, WebUI::AuthenticationLevel auth_level, Channel& response, const JobRec::SlotClaim& claim) override;
};

// Execute the startup script lines stored in non-volatile storage upon initialization
void  settings_execute_startup();
Error settings_execute_line(char* line, Channel& out, WebUI::AuthenticationLevel, const SlotContext& ctx);
// The unlock of $X (ProcessSettings.cpp): ConfigAlarm is refused; in Alarm, a stuck control pin
// refuses it (and raises a ControlPin alarm), otherwise the AlarmUnlock message and Idle; any
// other state is left as it is. Writes sys.state: call it on the protocol task. $X calls it, and
// so does the API start's unlock event (Protocol.cpp).
Error alarm_unlock();
Error do_command_or_setting(const char* key, char* value, WebUI::AuthenticationLevel auth_level, Channel&, const SlotContext& ctx);
Error execute_line(char* line, Channel& channel, WebUI::AuthenticationLevel auth_level);

extern enum_opt_t onoffOptions;
