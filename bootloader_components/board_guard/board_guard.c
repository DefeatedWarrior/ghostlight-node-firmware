/*
 * Wrong-firmware guard (bootloader hook).
 *
 * A firmware image says in its header how much flash it was built for. When
 * the chip has less, ESP-IDF's app startup fails an assert and the board
 * restarts over and over with nothing that says why (it happened when the
 * N16R8 prototype's 16 MB image went onto an 8 MB Ghostlight rev1). This hook
 * runs after the bootloader has set up the flash and, in that case, stops
 * there instead: it prints what is wrong every few seconds, plus a
 * machine-readable "#GL! {json}" line for the browser flasher, and never
 * starts the app. Installing the right firmware (which resets the board into
 * download mode) still works as usual.
 *
 * ESP32-S3 only: the original ESP32's bootloader is within 2 KB of its size
 * limit, and its 4 MB image is the smallest there is.
 */
#include <stdint.h>
#include <stdbool.h>
#include "sdkconfig.h"

/* Tells the linker to keep this file (see ESP-IDF's bootloader_hooks example) */
void bootloader_hooks_include(void)
{
}

#if CONFIG_IDF_TARGET_ESP32S3

#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_app_format.h"
#include "bootloader_flash.h"   /* bootloader_read_flash_id() */
#include "hal/wdt_hal.h"

static const char *TAG = "guard";

/* Read from the bootloader's own header by bootloader_init() */
extern esp_image_header_t bootloader_image_hdr;

/* Flash size in MB from the JEDEC ID's capacity byte, or 0 when the ID
 * doesn't follow the usual 2^n bytes code (then nothing is checked) */
static uint32_t chip_flash_mb(void)
{
    uint32_t id = bootloader_read_flash_id();
    if ((id & 0xFFFF) == 0 || (id & 0xFFFF) == 0xFFFF) return 0;
    uint32_t density = id & 0xFF;
    if (density < 0x14 || density > 0x19) return 0;   /* 1 MB .. 32 MB only */
    return 1u << (density - 0x14);
}

void bootloader_after_init(void)
{
    if (bootloader_image_hdr.spi_size >= ESP_IMAGE_FLASH_SIZE_MAX) return;
    uint32_t image_mb = 1u << bootloader_image_hdr.spi_size;
    uint32_t chip_mb = chip_flash_mb();
    if (chip_mb == 0 || chip_mb >= image_mb) return;

    /* Stop here for good: no watchdog resets */
    wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_disable(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);

    for (;;) {
        ESP_EARLY_LOGE(TAG, "WRONG FIRMWARE FOR THIS BOARD: it is built for %u MB of flash, "
                       "this chip has %u MB.", (unsigned)image_mb, (unsigned)chip_mb);
        ESP_EARLY_LOGE(TAG, "Nothing more will start. Install the firmware for your board: "
                       "https://defeatedwarrior.github.io/flasher.html");
        esp_rom_printf("#GL! {\"error\":\"wrong_firmware\",\"firmware_flash_mb\":%u,\"chip_flash_mb\":%u}\n",
                       (unsigned)image_mb, (unsigned)chip_mb);
        esp_rom_delay_us(3 * 1000 * 1000);
    }
}

#endif /* CONFIG_IDF_TARGET_ESP32S3 */
