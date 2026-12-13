#include "EventPin.h"

#include "src/Report.h"    // addPinReport
#include "src/Protocol.h"  // event_queue
#include "src/System.h"    // sys
#include "MachineConfig.h"

#include "Driver/fluidnc_gpio.h"
#include "src/JobRecord.h"  // the operator-hold latch (feed-hold pin)

namespace Machine {
    EventPin::EventPin(Event* event, const char* legend, Pin* pin) : _event(event), _legend(legend), _pin(pin), _locked(false) {}
    bool EventPin::get() { return _pin->read(); }

    void EventPin::gpioAction(int gpio_num, void* arg, bool active) {
        EventPin* obj = static_cast<EventPin*>(arg);
        obj->update(active);
        if (active && !obj->_locked) {
            if (obj->_event == &feedHoldEvent) {
                // Ruling 12, as the realtime '!': latched before the send, which a full queue
                // drops. Pin actions run from poll_gpios() in task context, never from an ISR,
                // so the record's critical section may be taken here.
                JobRec::instance().onOperatorHoldRequested();
            }
            protocol_send_event(obj->_event, obj);
        }
    }

    void EventPin::init() {
        if (_pin->undefined()) {
            log_debug("Event pin '" << _legend << "' not configured");
            return;
        }

        _pin->report(_legend);

        auto attr = Pin::Attr::Input;
        _pin->setAttr(attr);
        _gpio = _pin->getNative(Pin::Capabilities::Input);
        gpio_set_action(_gpio, gpioAction, (void*)this, _pin->getAttr().has(Pin::Attr::ActiveLow));
        
        _locked = false;
    }

    bool EventPin::locked() {
        return _locked;
    }

    void EventPin::lock() {
        _locked = true;
    }

    void EventPin::unlock() {
        _locked = false;
    }

    EventPin::~EventPin() { gpio_clear_action(_gpio); }
};
