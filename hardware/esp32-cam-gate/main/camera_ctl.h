#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_camera.h"
#include "esp_err.h"

// Foto pronta para enviar: o JPEG original da câmera ou, se houver rotação
// configurada, um JPEG novo já girado.
typedef struct {
    const uint8_t *buf;
    size_t len;
    int width;
    int height;
    camera_fb_t *fb;    // frame da câmera (NULL se já foi devolvido)
    uint8_t *owned;     // JPEG girado alocado aqui (NULL se não houve rotação)
} photo_t;

esp_err_t camera_ctl_init(void);

// Liga o flash, descarta frames antigos, captura e aplica a rotação de
// settings_get()->rotation. A câmera fica reservada (main e página web não
// capturam ao mesmo tempo) até camera_ctl_release().
bool camera_ctl_capture(photo_t *photo);
void camera_ctl_release(photo_t *photo);
