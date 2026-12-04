/*
 * Captura de tela para desenvolvimento (só com -DHERDR_DEV_SHOT).
 *
 * Lê comandos de um caractere pela USB Serial/JTAG e despeja o quadro atual em
 * base64 no log, entre marcadores; scripts/dev_shot.py manda os comandos e
 * remonta o PNG. O console principal é a UART0 e a USB é só o espelho de
 * saída, por isso a leitura passa pelo driver, não pelo stdin.
 */
#ifdef HERDR_DEV_SHOT

#include "dev_shot.h"

#include <stdio.h>

#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "mbedtls/base64.h"

static volatile char s_cmd;

static void reader_task(void *arg)
{
    (void)arg;
    uint8_t c;
    for (;;) {
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) == 1 && c > ' ') {
            s_cmd = (char)c;   /* o último vence; a UI consome a cada tick */
        }
    }
}

void dev_shot_init(void)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        ESP_LOGE("dev_shot", "driver install failed");
        return;
    }
    xTaskCreate(reader_task, "dev_shot", 2048, NULL, 2, NULL);
}

char dev_shot_take_cmd(void)
{
    char c = s_cmd;
    s_cmd = 0;
    return c;
}

void dev_shot_dump(void)
{
    lv_img_dsc_t *img = lv_snapshot_take(lv_scr_act(), LV_IMG_CF_TRUE_COLOR);
    if (!img) {
        printf("SHOT-FAIL\n");
        return;
    }
    printf("SHOT-BEGIN %d %d\n", (int)img->header.w, (int)img->header.h);
    /* 57 bytes viram 76 caracteres: uma linha de base64 por printf, para o
       log de outra task não cortar uma linha no meio */
    const uint8_t *p = img->data;
    size_t left = img->data_size;
    char line[80];
    while (left) {
        size_t n = left < 57 ? left : 57;
        size_t olen = 0;
        mbedtls_base64_encode((unsigned char *)line, sizeof(line), &olen, p, n);
        line[olen] = '\0';
        printf("%s\n", line);
        p += n;
        left -= n;
    }
    printf("SHOT-END\n");
    lv_snapshot_free(img);
}

#endif
