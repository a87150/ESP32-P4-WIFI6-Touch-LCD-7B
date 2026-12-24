/*
 * Temporary ESP32-C6 ESP-Hosted slave updater.
 *
 * This is intentionally gated by CONFIG_C6_OTA_ON_BOOT (default n) so a
 * production build never performs a co-processor update on its own.
 *
 * The OTA image is read from the root of the littlefs "storage" partition.
 * After a successful write + activate the host restarts so ESP-Hosted can
 * resynchronise with the rebooted C6.
 */

#include "sdkconfig.h"

#if CONFIG_C6_OTA_ON_BOOT

#include <cstdint>
#include <cstdio>
#include <cstring>

#include <dirent.h>

#include "esp_event.h"
#include "esp_err.h"
#include "esp_hosted.h"
#include "esp_hosted_ota.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char *TAG = "C6_OTA";
constexpr const char *MOUNT_POINT = "/littlefs";
constexpr const char *PARTITION_LABEL = "storage";
constexpr uint32_t CHUNK_SIZE = 4096;
constexpr uint32_t TARGET_MAJOR = 2;
constexpr uint32_t TARGET_MINOR = 12;
constexpr uint32_t TARGET_PATCH = 3;

// write_image() results.
constexpr int OTA_BEGIN_FAILED = -1;         // No OTA state was entered.
constexpr int OTA_WRITE_FAILED = -2;         // OTA entered but write/end failed.
constexpr int OTA_WRITTEN_NOT_ACTIVATED = 0; // Image written; activate failed.
constexpr int OTA_ACTIVATED = 1;             // Image written and activated.

bool is_bin_name(const char *name)
{
    const char *dot = std::strrchr(name, '.');
    return dot != nullptr && std::strcmp(dot, ".bin") == 0;
}

bool find_image(char *path, size_t path_len)
{
    DIR *dir = opendir(MOUNT_POINT);
    if (dir == nullptr) {
        ESP_LOGE(TAG, "Cannot open %s", MOUNT_POINT);
        return false;
    }

    bool found = false;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (!is_bin_name(entry->d_name)) {
            continue;
        }
        const int written = std::snprintf(path, path_len, "%s/%s", MOUNT_POINT, entry->d_name);
        if (written > 0 && static_cast<size_t>(written) < path_len) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

// Keep a failed image around for inspection, but strip the ".bin" suffix so the
// next boot does not pick it up again.
void mark_failed(const char *path)
{
    char failed[320] = {};
    const size_t len = std::strlen(path);
    if (len > 4 && std::strcmp(path + len - 4, ".bin") == 0) {
        std::snprintf(failed, sizeof(failed), "%.*s.failed", static_cast<int>(len - 4), path);
    } else {
        std::snprintf(failed, sizeof(failed), "%s.failed", path);
    }
    if (std::rename(path, failed) != 0) {
        ESP_LOGW(TAG, "Could not rename %s; removing it", path);
        std::remove(path);
    } else {
        ESP_LOGW(TAG, "Marked failed image as %s", failed);
    }
}

int write_image(FILE *file, long size)
{
    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slave_ota_begin failed: %s", esp_err_to_name(err));
        return OTA_BEGIN_FAILED;
    }
    ESP_LOGI(TAG, "C6 OTA session started (%ld bytes)", size);

    // Keep the 4 KB transfer buffer out of the app_main stack. The default main
    // task stack is only a few KB, and a stack-local buffer trips the stack
    // protector before the first OTA RPC. This runs once, so static storage is
    // safe, and .bss is internal RAM (DMA-capable) as required by the SDIO path.
    static uint8_t buffer[CHUNK_SIZE] __attribute__((aligned(4)));
    long total = 0;
    while (true) {
        const size_t n = std::fread(buffer, 1, sizeof(buffer), file);
        if (n == 0) {
            break;
        }
        err = esp_hosted_slave_ota_write(buffer, static_cast<uint32_t>(n));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "slave_ota_write failed at %ld: %s", total, esp_err_to_name(err));
            (void)esp_hosted_slave_ota_end();
            return OTA_WRITE_FAILED;
        }
        total += static_cast<long>(n);
        if ((total % (64 * 1024)) == 0) {
            ESP_LOGI(TAG, "C6 OTA progress: %ld/%ld", total, size);
        }
    }

    if (std::ferror(file)) {
        ESP_LOGE(TAG, "Read error while loading the image");
        (void)esp_hosted_slave_ota_end();
        return OTA_WRITE_FAILED;
    }
    if (total != size) {
        ESP_LOGE(TAG, "Short image read: %ld/%ld", total, size);
        (void)esp_hosted_slave_ota_end();
        return OTA_WRITE_FAILED;
    }

    err = esp_hosted_slave_ota_end();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slave_ota_end failed: %s", esp_err_to_name(err));
        return OTA_WRITE_FAILED;
    }

    ESP_LOGI(TAG, "C6 image written; activating");
    err = esp_hosted_slave_ota_activate();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slave_ota_activate failed: %s", esp_err_to_name(err));
        return OTA_WRITTEN_NOT_ACTIVATED;
    }

    return OTA_ACTIVATED;
}

} // namespace

bool c6_ota_boot_try(void)
{
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = MOUNT_POINT;
    conf.partition_label = PARTITION_LABEL;
    conf.format_if_mount_failed = false;
    conf.dont_mount = false;

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "littlefs mount failed: %s", esp_err_to_name(err));
        return false;
    }

    char path[256] = {};
    if (!find_image(path, sizeof(path))) {
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        return false;
    }
    ESP_LOGW(TAG, "Found C6 firmware image: %s", path);

    FILE *file = std::fopen(path, "rb");
    if (file == nullptr) {
        ESP_LOGE(TAG, "Cannot open %s", path);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        return false;
    }

    if (std::fseek(file, 0, SEEK_END) != 0) {
        ESP_LOGE(TAG, "Cannot seek %s", path);
        std::fclose(file);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        return false;
    }
    const long size = std::ftell(file);
    if (size <= 0 || std::fseek(file, 0, SEEK_SET) != 0) {
        ESP_LOGE(TAG, "Invalid image size for %s", path);
        std::fclose(file);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        return false;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Default event loop creation failed: %s", esp_err_to_name(err));
    }

    int host_err = esp_hosted_init();
    if (host_err != 0) {
        ESP_LOGE(TAG, "esp_hosted_init failed: %d", host_err);
        std::fclose(file);
        mark_failed(path);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        ESP_LOGW(TAG, "Restarting host after ESP-Hosted init failure");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
        return false;
    }

    host_err = esp_hosted_connect_to_slave();
    if (host_err != 0) {
        ESP_LOGE(TAG, "esp_hosted_connect_to_slave failed: %d", host_err);
        std::fclose(file);
        mark_failed(path);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        ESP_LOGW(TAG, "Restarting host after ESP-Hosted connect failure");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
        return false;
    }

    esp_hosted_coprocessor_fwver_t version = {};
    if (esp_hosted_get_coprocessor_fwversion(&version) == 0) {
        ESP_LOGI(TAG, "C6 current firmware: %u.%u.%u",
                 static_cast<unsigned>(version.major1),
                 static_cast<unsigned>(version.minor1),
                 static_cast<unsigned>(version.patch1));
        if (version.major1 == TARGET_MAJOR && version.minor1 == TARGET_MINOR &&
            version.patch1 == TARGET_PATCH) {
            ESP_LOGI(TAG, "C6 is already at %u.%u.%u; removing image",
                     static_cast<unsigned>(TARGET_MAJOR),
                     static_cast<unsigned>(TARGET_MINOR),
                     static_cast<unsigned>(TARGET_PATCH));
            std::fclose(file);
            std::remove(path);
            esp_vfs_littlefs_unregister(PARTITION_LABEL);
            ESP_LOGW(TAG, "C6 already matches; restarting host to resync");
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
            return false;
        }
    } else {
        ESP_LOGW(TAG, "Could not read the C6 firmware version; proceeding");
    }

    const int result = write_image(file, size);
    std::fclose(file);

    if (result == OTA_BEGIN_FAILED) {
        mark_failed(path);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        ESP_LOGW(TAG, "C6 OTA could not start; restarting host to recover");
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_restart();
        return false;
    }

    if (result != OTA_ACTIVATED) {
        // Either the write/end failed or the activate RPC is unsupported. The
        // C6 may be left in an OTA state. Restart the host: the SDIO transport
        // resets the C6 on boot, so recovery is automatic. Mark the image as
        // failed first so the updater cannot loop.
        mark_failed(path);
        esp_vfs_littlefs_unregister(PARTITION_LABEL);
        ESP_LOGW(TAG, "C6 OTA did not activate cleanly; restarting host to recover");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
        return false;
    }

    std::remove(path);
    esp_vfs_littlefs_unregister(PARTITION_LABEL);
    ESP_LOGW(TAG, "C6 OTA complete; restarting host in 2.5 seconds");
    vTaskDelay(pdMS_TO_TICKS(2500));
    esp_restart();
    return false;
}

#endif // CONFIG_C6_OTA_ON_BOOT
