#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class PigeonApp: public systems::phone::App {
public:
    static PigeonApp *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);
    ~PigeonApp();

    using systems::phone::App::startRecordResource;
    using systems::phone::App::endRecordResource;

    void requestClose(void);

protected:
    PigeonApp(bool use_status_bar, bool use_navigation_bar);

    bool init(void) override;
    bool deinit(void) override;
    bool run(void) override;
    bool back(void) override;
    bool close(void) override;

private:
    static PigeonApp *_instance;
};

} // namespace esp_brookesia::apps
#ifdef __cplusplus
extern "C" {
#endif
void pigeon_app_force_link(void);
#ifdef __cplusplus
}
#endif
