#include "src/Machine/CardDetectPin.h"
#include "src/Machine/EventPin.h"
#include "src/Machine/MachineConfig.h"  // config
#include "src/Protocol.h"  // protocol_send_event_from_ISR()
#include "src/WifiSetupFile.h"
#include "src/MediaGen.h"  // spec 6.2: every card-detect edge bumps media_gen
#include "src/MediaLock.h"  // spec 9.6: the edge's bump, unmount and mount
#ifdef USE_SDMMC
#include "Driver/sdmmc.h"
#else
#include "Driver/sdspi.h"
#endif

namespace Machine {
    CardDetectPin::CardDetectPin(Pin& pin) :
        EventPin(&cardDetectEvent, "Card Detect", &pin) {
    }

    void CardDetectPin::init() {
        EventPin::init();
        if (_pin->undefined()) {
            return;
        }
        // Record physical presence from the pin before update() is called.
        // update() skips side-effects (mount/menu) until systemIsInitialized,
        // but the fail-fast mount guard in sd_mount() relies on sd_cd_pin_present
        // being set from real hardware at boot. Pin active-low: high == absent,
        // low == present, matching update()'s own convention.
        sd_set_card_present(!get());
        update(get());
    }

    void CardDetectPin::update(bool value) {
        // Spec 9.6: the generation bump, the unmount and the mount run under
        // the media lock, so an SD upload's "same card?" check and its removal
        // or commit (UploadCleanup::withCardUnchanged) are atomic against a
        // card change. The menu rebuild, the screensaver and wifi_setup.txt
        // run after it.
        bool initialized;
        {
            MediaLock::Guard lock(MediaLock::mutex());
            // Spec 6.2: every card-detect edge delivered bumps the media
            // generation, first, on both edges, so the upload cache never
            // vouches for a file across a card change.
            MediaGen::onCardDetectEdge();
            initialized = config->_systemIsInitialized;
            if (initialized) {
                // Mount/unmount SD card based on card detect value (active-low).
                // Notify the driver of physical presence before attempting any
                // mount so sd_mount() can skip the blocking VFS call when absent.
                // Both edges are main's synchronous mount and unmount (plan PD8).
                if (value) {
                    sd_set_card_present(false);
                    sd_unmount();
                } else {
                    sd_set_card_present(true);
                    sd_mount();
                }
            }
        }
        if (!initialized) {
            return;
        }

        log_debug("Update in card detect pin");
        if (value) {
            // Update the files menu based on SD listing
            sd_populate_files_menu();
        } else {
            if (config->_oled) {
                config->_oled->saver_wake();
            }
            afterInsertion();
        }
    }

    void CardDetectPin::afterInsertion() {
        // Check for wifi_setup.txt after mount (may reboot)
        check_wifi_setup_file();
        // Update the files menu based on SD listing
        sd_populate_files_menu();
    }
}
