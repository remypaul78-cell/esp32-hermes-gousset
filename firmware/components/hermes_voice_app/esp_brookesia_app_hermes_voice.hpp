#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class HermesVoice: public systems::phone::App {
public:
    static HermesVoice *requestInstance(bool use_status_bar = false, bool use_navigation_bar = true);
    ~HermesVoice();

    using systems::phone::App::startRecordResource;
    using systems::phone::App::endRecordResource;

protected:
    HermesVoice(bool use_status_bar, bool use_navigation_bar);

    bool init(void) override;
    bool deinit(void) override;
    bool run(void) override;
    bool back(void) override;
    bool close(void) override;

private:
    static HermesVoice *_instance;
};

} // namespace esp_brookesia::apps

// --- Global C API for physical button (GPIO0 BOOT) ---
// These are callable from main.cpp to trigger voice from any screen
#ifdef __cplusplus
extern "C" {
#endif

// Call when BOOT button is pressed (start listening)
void hermes_voice_button_press(void);

// Call when BOOT button is released (stop listening → transcribe)
void hermes_voice_button_release(void);

// Call when BOOT button is pressed AGAIN after transcript (confirm & send)
void hermes_voice_button_confirm(void);

// Call when BOOT button is long-pressed (cancel)
void hermes_voice_button_cancel(void);

// Get current state: 0=idle, 1=listening, 2=transcript_ready, 3=sending
int hermes_voice_get_state(void);

// Initialize the GPIO0 button handler (call from app_main)
void hermes_voice_button_init(void);

// --- App integration (set from main.cpp after registry install) ---
// Register the Phone pointer so boot_btn_task can send AppEvents.
void hermes_voice_set_phone(void *phone);

// Register the Hermes app id so GPIO0 button can relaunch Hermes when Pigeon is open.
void hermes_voice_set_app_id(int id);

#ifdef __cplusplus
}
#endif