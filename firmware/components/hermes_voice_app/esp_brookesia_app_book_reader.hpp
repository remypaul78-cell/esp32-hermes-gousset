/*
 * SPDX-License-Identifier: CC0-1.0
 *
 * BookReader — lecteur de livre pour ESP32 gousset (Waveshare AMOLED 1.75")
 *
 * Récupère la liste des livres + chapitres + texte depuis le serveur relay
 * Hermes (49.13.237.85:18791) via HTTP POST /control, puis joue le TTS
 * correspondant via I2S (réutilise bsp_get_i2s_tx_chan et le pattern de
 * téléchargement binaire de HermesVoice). Affiche le texte qui défile
 * pendant la lecture.
 *
 * Le bouton GPIO0 (BOOT) est partagé avec l'app vocale :
 *   - double-appui (au lieu d'un appui court) depuis n'importe quel écran
 *     → ouvre le BookReader (ou le ferme s'il est ouvert)
 *   - appui court dans la liste livre → chapitre suivant
 *   - appui court dans la liste chapitre → lance la lecture
 *   - appui court pendant lecture → pause / play
 *   - appui long pendant lecture → retour à la liste des chapitres
 *   - double-appui pendant lecture → bascule mode audio+texte ↔ audio seul
 */

#pragma once

#include <string>
#include <vector>
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class BookReader: public systems::phone::App {
public:
    static BookReader *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);
    ~BookReader();

    using systems::phone::App::startRecordResource;
    using systems::phone::App::endRecordResource;

    // Public helper so the free C API (button handlers) can ask the app
    // to close itself on the LVGL thread. The base class `notifyCoreClosed()`
    // is `protected` so we expose this thin wrapper that handles the
    // close request without leaking internal access.
    void requestClose(void);

protected:
    BookReader(bool use_status_bar, bool use_navigation_bar);

    bool init(void) override;
    bool deinit(void) override;
    bool run(void) override;
    bool back(void) override;
    bool close(void) override;

private:
    static BookReader *_instance;
};

} // namespace esp_brookesia::apps

// --- Global C API for physical button (GPIO0 BOOT) ---------------------
// Appelées depuis le handler de bouton de hermes_voice_app pour router
// les appuis vers le BookReader quand il est actif.
#ifdef __cplusplus
extern "C" {
#endif

// Indique au BookReader qu'on est dans l'écran "liste de livres" et que
// le prochain appui court doit ouvrir la sélection.
void book_reader_open_from_button(void);

// Appui court sur GPIO0 pendant que le BookReader est actif.
// Comportement dépend de l'état interne (sélection, lecture, pause, …).
void book_reader_button_press(void);

// Appui long sur GPIO0 (>=1500 ms) pendant que le BookReader est actif.
void book_reader_button_cancel(void);

// Double-appui sur GPIO0 (deux courts en <400 ms) pendant que le BookReader est actif.
void book_reader_button_double(void);

// Active / désactive le routage des appuis vers le BookReader.
// Quand actif (true), le voice app n'écoute plus le bouton.
// Quand inactif, c'est le voice app qui prend la main.
void book_reader_set_active(bool active);

// Est-ce que le BookReader gère actuellement le bouton ?
bool book_reader_is_active(void);

#ifdef __cplusplus
}
#endif
