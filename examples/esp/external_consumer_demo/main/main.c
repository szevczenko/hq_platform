/*
 * external_consumer_demo — minimal standalone ESP-IDF application that
 * consumes hq_platform as an external collection of ESP-IDF components.
 *
 * This fixture demonstrates the documented external-component mechanism:
 *   - the hq_platform component directories under src/ are registered
 *     through EXTRA_COMPONENT_DIRS in the top-level CMakeLists.txt,
 *   - application-level dependencies are declared with normal ESP-IDF
 *     REQUIRES declarations in main/CMakeLists.txt,
 *   - only public hq_platform headers are included, and
 *   - at least one existing public API is called from each of the
 *     osal, wifi and integration components (the integration through the
 *     integration-neutral hq_integration.h contract, implemented by the
 *     ThingsBoard component selected in defconfig/esp.defconfig).
 *
 * The HAL is intentionally not consumed here: this fixture neither includes
 * nor calls any HAL public API, so it does not declare the HAL as a
 * dependency.  The portable HAL registers under the collision-free ESP-IDF
 * component name "hq_hal" (derived from src/hal/hq_hal — registering src/hal
 * directly would override the framework "hal" component); the repository's
 * own builds validate that registration, and the API is covered by the
 * host/POSIX unit tests (driving GPIO/PWM pads would require board-specific
 * pin wiring).
 *
 * It deliberately does not copy or duplicate any hq_platform source file and
 * does not add hq_platform component-private include directories manually.
 */

#include <stdio.h>
#include <string.h>

#include "hq_integration.h"
#include "osal_log.h"
#include "osal_task.h"
#include "wifi_managment.h"

#ifndef DEMO_WIFI_SSID
#define DEMO_WIFI_SSID "external-consumer-demo"
#endif

#ifndef DEMO_WIFI_PASSWORD
#define DEMO_WIFI_PASSWORD "hq-platform-demo"
#endif

static int demo_osal(void)
{
    uint32_t uptime_ms = osal_task_get_time_ms();

    osal_log_info("[demo] osal OK: uptime=%lu ms", (unsigned long)uptime_ms);

    return (osal_task_delay_ms(10) == OSAL_SUCCESS) ? 0 : -1;
}

static int demo_wifi(void)
{
    wifi_mgmt_set_wifi_type(T_WIFI_TYPE_CLIENT);
    wifi_mgmt_init();

    if (!wifi_mgmt_set_ap_name(DEMO_WIFI_SSID, strlen(DEMO_WIFI_SSID))) {
        osal_log_error("[demo] wifi: failed to set SSID");
        return -1;
    }
    if (!wifi_mgmt_set_password(DEMO_WIFI_PASSWORD, strlen(DEMO_WIFI_PASSWORD))) {
        osal_log_error("[demo] wifi: failed to set password");
        return -1;
    }

    osal_log_info("[demo] wifi OK: type=%d ssid=%s",
                  (int)T_WIFI_TYPE_CLIENT, DEMO_WIFI_SSID);
    return 0;
}

static int demo_integration(void)
{
    hq_integration_config_t config;
    hq_integration_status_t status;

    memset(&config, 0, sizeof(config));
    config.endpoint = "mqtt://thingsboard.local:1883";
    config.integration_id = "external-consumer-demo";
    config.credential = "external-consumer-demo-token";
    config.device_name = "external_consumer_demo";

    if (hq_integration_init(&config) != HQ_INTEGRATION_OK) {
        osal_log_error("[demo] integration: hq_integration_init failed");
        return -1;
    }

    if (hq_integration_status(&status) == HQ_INTEGRATION_OK &&
        status.connection == HQ_INTEGRATION_CONNECTION_READY) {
        (void)hq_integration_publish_state("{\"demo_counter\":1}");
    } else {
        osal_log_info("[demo] integration: not connected, skipping state");
    }

    hq_integration_deinit();
    osal_log_info("[demo] integration OK");
    return 0;
}

void app_main(void)
{
    osal_log_info("[demo] external consumer demo starting");

    if (demo_osal() != 0) {
        osal_log_error("[demo] osal demo failed");
        return;
    }
    if (demo_wifi() != 0) {
        osal_log_error("[demo] wifi demo failed");
        return;
    }
    if (demo_integration() != 0) {
        osal_log_error("[demo] integration demo failed");
        return;
    }

    osal_log_info("[demo] external consumer demo finished successfully");
}