#pragma once

#include "EventPin.h"

namespace Machine {
    class CardDetectPin : public EventPin {
    private:
        bool     _value   = 0;

    public:
        CardDetectPin(Pin& pin);

        void update(bool value) override;

        void init();

        // What the insertion edge does once the card is mounted (or the mount
        // failed): the wifi_setup.txt check and the menu rescan. Called inline
        // by update() after sd_mount() (plan PD8).
        static void afterInsertion();
    };
}
