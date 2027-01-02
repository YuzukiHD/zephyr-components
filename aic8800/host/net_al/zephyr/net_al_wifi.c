/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 *
 * The station functions the Zephyr WiFi management interface needs (scan, join,
 * leave, status) on top of the interface calls of the WiFi core. All of them are
 * blocking and meant to be called from a thread of their own.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>

#include "lmac_types.h"
#include "fhost_wpa.h"
#include "fhost_config.h"
#include "fhost_cntrl.h"
#include "fhost_api.h"
#include "rtos_al.h"
#include "net_al.h"
#include "fhost.h"
#include "mac.h"
#include "rwnx_utils.h"
#include "wifi.h"
#include "wlan_if.h"
#include "aic_log.h"
#include "aic_zif.h"
#include "aic8800/aic8800.h"

static bool wifi_started;
static bool p2p_active;
static bool teardown_pending;
static uint8_t last_ssid[33];
static uint8_t last_ssid_len;

static void wifi_event(AIC_WIFI_EVENT event, aic_wifi_event_data *data)
{
    switch (event) {
    case JOIN_SUCCESS_EVENT:
        aicz_link_event(AICZ_LINK_CONNECTED);
        break;
    case STA_DISCONNECT_EVENT:
    case LEAVE_RESULT_EVENT:
        aicz_link_event(AICZ_LINK_DISCONNECTED);
        break;
    default:
        break;
    }
}

/*
 * The chip is started once, by whoever needs it first (a join or scan request, or the Bluetooth
 * transport); the others wait until it is running.
 */
static K_MUTEX_DEFINE(start_lock);

extern void aic_mem_stats(size_t *used, size_t *peak);
extern void aic_mem_release(void);
extern void aic_state_save_initial(void);
extern void aic_state_reset(void);
extern bool aic_sdio_quiesce(int timeout_ms);
extern void aic_sdio_irq_off(void);
extern void aic_bt_reset_assert(void);
extern void platform_pwr_en_pin_set(bool en);

static int teardown_chip_locked(void)
{
    size_t used, peak;
    void *wake_fd_locks[AICZ_WAKE_MAX_SLOTS] = {0};
    size_t wake_fd_lock_cnt = 0;

    /* stop new SDIO requests and wait for any in-flight SDHC op to release its lock */
    if (!aic_sdio_quiesce(2000)) {
        teardown_pending = true;
        AIC_LOG_PRINTF("teardown deferred: SDIO bus quiesce timed out\n");
        return -ETIMEDOUT;
    }
    /* stop new private wake-socket operations and wait for in-flight send/recv/open/close
     * to exit their Zephyr fdtable mutex before aborting driver tasks */
    if (!aicz_l2_quiesce(2000)) {
        teardown_pending = true;
        AIC_LOG_PRINTF("teardown deferred: wake socket I/O quiesce timed out\n");
        return -ETIMEDOUT;
    }
    /* Pin the fd locks while aborting tasks so no aborted owner can block close. */
    if (aicz_wake_quiesce_locks(2000, wake_fd_locks, &wake_fd_lock_cnt) != 0) {
        teardown_pending = true;
        AIC_LOG_PRINTF("teardown deferred: wake fd lock quiesce timed out\n");
        return -ETIMEDOUT;
    }
    rtos_al_shutdown();
    aicz_l2_fd_locks_release(wake_fd_locks, wake_fd_lock_cnt);
    aicz_wake_close_all();
    /* ensure the card interrupt stays disabled after all driver tasks have stopped */
    aic_sdio_irq_off();
    platform_pwr_en_pin_set(false);
#ifdef CONFIG_AIC8800_BT
    aic_bt_reset_assert();
#endif
    aic_mem_stats(&used, &peak);
    AIC_LOG_PRINTF("stopped, the driver had %u KiB allocated (at most %u KiB)\n",
                   (unsigned int)(used / 1024), (unsigned int)(peak / 1024));
    /* the static data of the driver as it was at the boot, then the memory back to the arena */
    aic_state_reset();
    aicz_l2_reset();
    wifi_started = false;
    p2p_active = false;
    teardown_pending = false;
    aic_mem_release();
    return 0;
}

int aicz_wifi_start(void)
{
    int ret = 0;

    k_mutex_lock(&start_lock, K_FOREVER);
    if (teardown_pending || p2p_active) {
        ret = -EBUSY;
    } else if (!wifi_started) {
        aic_state_save_initial();
        ret = aic_wifi_init(WIFI_MODE_STA, 0, NULL);
        if (ret == 0) {
            aic_wifi_event_register(wifi_event);
            wifi_started = true;
        } else {
            int td_ret = teardown_chip_locked();

            if (td_ret < 0) {
                ret = td_ret;
            }
        }
    }
    k_mutex_unlock(&start_lock);

    return ret;
}

int aic8800_start(void)
{
    return aicz_wifi_start();
}

bool aic8800_running(void)
{
    return wifi_started && !teardown_pending;
}

bool aicz_teardown_pending(void)
{
    return teardown_pending;
}

void aic8800_memory(size_t *used, size_t *peak)
{
    aic_mem_stats(used, peak);
}

static int stop_locked(void)
{
    int ret = 0;
    int td_ret;

    /* leave the network first, so that the chip is quiet */
#ifdef CONFIG_AIC8800_P2P_WFD
    if (p2p_active) {
        fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "P2P_GROUP_REMOVE *");
        wlan_stop_p2p();
    } else
#endif
    {
        ret = aicz_wifi_disconnect();
    }
    k_msleep(200);
    aicz_zif_down();
    td_ret = teardown_chip_locked();
    if (td_ret < 0) {
        return td_ret;
    }
    return ret < 0 ? ret : 0;
}

int aic8800_stop(void)
{
    int ret;

    k_mutex_lock(&start_lock, K_FOREVER);
    if (teardown_pending) {
        ret = teardown_chip_locked();
    } else if (wifi_started) {
        ret = stop_locked();
    } else {
        ret = -EALREADY;
    }
    k_mutex_unlock(&start_lock);
    return ret;
}

#ifdef CONFIG_AIC8800_P2P_WFD
int aicz_p2p_start(const char *name, const char *passphrase, uint16_t rtsp_port)
{
    struct aic_p2p_cfg group = {0};
    char command[128];
    int ret;

    k_mutex_lock(&start_lock, K_FOREVER);
    if (teardown_pending || wifi_started) {
        k_mutex_unlock(&start_lock);
        return -EBUSY;
    }
    aic_state_save_initial();
    ret = aic_wifi_init(WIFI_MODE_P2P, 0, NULL);
    if (ret != 0) {
        int td_ret = teardown_chip_locked();

        k_mutex_unlock(&start_lock);
        return td_ret < 0 ? td_ret : -EIO;
    }
    wifi_started = p2p_active = true;
    group.aic_p2p_ssid.length = 8;
    memcpy(group.aic_p2p_ssid.array, "Miracast", 8);
    group.aic_ap_passwd.length = strlen(passphrase);
    memcpy(group.aic_ap_passwd.array, passphrase, group.aic_ap_passwd.length);
    group.channel = 6;
    wlan_start_p2p(&group);
    extern uint8_t p2p_started;
    if (!p2p_started) {
        ret = -EIO;
        goto out;
    }
    /* Pass strings through %s: the control API itself is a printf-style function. */
    snprintf(command, sizeof(command), "SET device_name %s", name);
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "%s", command);
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "SET config_methods virtual_push_button");
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "SET wifi_display 1");
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000,
                              "WFD_SUBELEM_SET 0 00060011%04X0032", rtsp_port);
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "SET p2p_group_idle 0");
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 10000,
                              "P2P_GROUP_ADD pass=%s freq=2437", passphrase);
    if (ret) goto out;
    ret = fhost_wpa_enable_network(0, 20000);
    if (ret) goto out;
    ret = fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "WPS_PBC");
out:
    if (ret) {
        int stop_ret = stop_locked();

        k_mutex_unlock(&start_lock);
        return stop_ret == -ETIMEDOUT ? -ETIMEDOUT : -EIO;
    }
    k_mutex_unlock(&start_lock);
    return 0;
}

int aicz_p2p_accept(void)
{
    int ret;

    k_mutex_lock(&start_lock, K_FOREVER);
    if (teardown_pending) {
        k_mutex_unlock(&start_lock);
        return -EBUSY;
    }
    ret = !p2p_active ? -ENETDOWN :
        fhost_wpa_execute_cmd(0, NULL, NULL, 1000, "WPS_PBC");
    k_mutex_unlock(&start_lock);
    return ret ? (ret < 0 ? ret : -EIO) : 0;
}
#endif

const uint8_t *aicz_wifi_mac(void)
{
    return get_mac_address();
}

static uint8_t scan_security(const struct mac_scan_result *r)
{
    if (r->akm == 0)
        return 0;
    if (r->akm & (CO_BIT(MAC_AKM_SAE) | CO_BIT(MAC_AKM_FT_OVER_SAE)))
        return 3;
    if (r->akm & (CO_BIT(MAC_AKM_PSK) | CO_BIT(MAC_AKM_PSK_SHA256) | CO_BIT(MAC_AKM_FT_PSK)))
        return 2;
    if (r->akm & CO_BIT(MAC_AKM_PRE_RSN))
        return 1;

    return 4;
}

int aicz_wifi_scan(void (*cb)(const struct aicz_scan_ap *ap, void *arg), void *arg)
{
    struct fhost_cntrl_link *link;
    struct mac_scan_result result;
    int ret, idx = 0;

    ret = aicz_wifi_start();
    if (ret)
        return ret;

    link = fhost_cntrl_cfgrwnx_link_open();
    if (link == NULL) {
        aic_dbg("Failed to open link with control task\n");
        return -1;
    }

    ret = fhost_scan(link, 0, NULL);
    if (ret < 0) {
        fhost_cntrl_cfgrwnx_link_close(link);
        return ret;
    }

    while (fhost_get_scan_results(link, idx++, 1, &result)) {
        struct aicz_scan_ap ap = {0};

        ap.ssid_len = result.ssid.length > 32 ? 32 : result.ssid.length;
        memcpy(ap.ssid, result.ssid.array, ap.ssid_len);
        memcpy(ap.bssid, result.bssid.array, 6);
        if (result.chan) {
            ap.band = result.chan->band;
            ap.channel = phy_freq_to_channel(result.chan->band, result.chan->freq);
        }
        ap.rssi = result.rssi;
        ap.security = scan_security(&result);
        cb(&ap, arg);
    }
    fhost_cntrl_cfgrwnx_link_close(link);

    return 0;
}

int aicz_wifi_connect(const uint8_t *ssid, size_t ssid_len, const uint8_t *psk, size_t psk_len,
                      uint8_t channel)
{
    char ssid_str[33];
    char psk_str[65];
    struct vif_info_tag *vif;
    int ret;

    if (ssid_len == 0 || ssid_len > 32 || psk_len > 64)
        return -1;

    ret = aicz_wifi_start();
    if (ret)
        return ret;

    memcpy(ssid_str, ssid, ssid_len);
    ssid_str[ssid_len] = '\0';
    memcpy(last_ssid, ssid, ssid_len);
    last_ssid_len = ssid_len;
    if (psk_len) {
        memcpy(psk_str, psk, psk_len);
        psk_str[psk_len] = '\0';
    }

    /* after a leave the interface has to be set up again */
    vif = fhost_to_mac_vif(0);
    if (vif == NULL || vif->type != VIF_STA) {
        ret = wlan_start_sta((uint8_t *)ssid_str, (uint8_t *)"", -1);
        if (ret < 0)
            return ret;
    }

    set_sta_connect_chan_num(channel);

    return wlan_sta_connect((uint8_t *)ssid_str, psk_len ? (uint8_t *)psk_str : NULL, 0);
}

int aicz_wifi_disconnect(void)
{
    struct vif_info_tag *vif;

    if (teardown_pending)
        return -EBUSY;
    vif = fhost_to_mac_vif(0);
    if (!wifi_started || vif == NULL || vif->type != VIF_STA)
        return 0;

    return wlan_disconnect_sta(0);
}

int aicz_wifi_sta_info(struct aicz_sta_info *info)
{
    struct vif_info_tag *vif = (wifi_started && !teardown_pending) ? fhost_to_mac_vif(0) : NULL;

    memset(info, 0, sizeof(*info));
    if (vif == NULL || vif->type != VIF_STA || !vif->active)
        return 0;
    if (vif->u.sta.ap_id == INVALID_STA_IDX)
        return 0;

    info->connected = true;
    memcpy(info->ssid, last_ssid, last_ssid_len);
    info->ssid_len = last_ssid_len;
    memcpy(info->bssid, sta_info_tab[vif->u.sta.ap_id].mac_addr.array, 6);
    info->band = vif->chan.band;
    info->channel = phy_freq_to_channel(vif->chan.band, vif->chan.prim20_freq);

    return 0;
}
