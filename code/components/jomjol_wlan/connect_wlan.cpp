#include "connect_wlan.h"

#include <string.h>
#include <stdlib.h>
#include <fstream>
#include <vector>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <memory>
#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_wnm.h"
#include "esp_rrm.h"
#include "esp_mbo.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include <netdb.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "nvs_flash.h"
#include "mbedtls/platform_util.h"

#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/dhcp.h"
#ifdef ENABLE_MQTT
    #include "interface_mqtt.h"
#endif //ENABLE_MQTT

#include "ClassLogFile.h"
#include "read_wlanini.h"
#include "wlan_confirm.h"
#include "basic_auth.h"
#include "Helper.h"
#include "statusled.h"
#include "sd_partitions.h"
#include "fmt_int64.h"
#include "diag_err_name.h"

#include "../../include/defines.h"

#if (ESP_IDF_VERSION_MAJOR >= 5)
#include "soc/periph_defs.h"
#include "esp_private/periph_ctrl.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_periph.h"
#include "soc/io_mux_reg.h"
#include "esp_rom_gpio.h"
#define gpio_pad_select_gpio esp_rom_gpio_pad_select_gpio
#define gpio_matrix_in(a,b,c) esp_rom_gpio_connect_in_signal(a,b,c)
#define gpio_matrix_out(a,b,c,d) esp_rom_gpio_connect_out_signal(a,b,c,d)
#define ets_delay_us(a) esp_rom_delay_us(a)
#endif

#include "../esp-protocols/components/mdns/include/mdns.h" 


static const char *TAG = "WIFI";

static bool APWithBetterRSSI = false;
static volatile bool WIFIConnected = false;
static int WIFIReconnectCnt = 0;
static volatile bool WIFIReconfiguring = false;	// Set while the STA settings get replaced: no automatic reconnect until the next WIFI_EVENT_STA_START
static bool mdnsStarted = false;
static bool mdnsDiagOff = false;	// WlanDiagMdnsOff(): no mDNS again until reboot
static std::string driverStoredSSID = "";		// STA settings stored by the WiFi driver (NVS) at boot, before they get overwritten
static std::string driverStoredPassword = "";
static bool wifiInitDone = false;				// wifi_init_sta() initialized the WiFi driver
static int driverStaConfigStoredCache = -1;		// Result of WlanDriverStaConfigStored() before wifi_init_sta(): -1 unknown, 0 no, 1 yes
static void (*unconfirmedTimeoutHandler)(void) = NULL;	// Called if unconfirmed flash settings get no IP in time (setup access point)

/* Driver configuration calls since boot, for /api/v1/wifi. esp_wifi_set_config / esp_wifi_set_storage are only made while
 * the station is not started (wifi_init_sta before esp_wifi_start, wifi_switch_settings / wifi_restart_active after
 * esp_wifi_stop): stock v16.1.0 never reconfigures a connected station, and doing so (formerly after the first IP, to put
 * proven settings into the driver's NVS) is the suspect for heavy packet loss on a connected board. The counter of calls
 * while connected must stay 0. */
static std::atomic<uint32_t> wifiSetConfigCalls{0};
static std::atomic<uint32_t> wifiSetStorageCalls{0};
static std::atomic<uint32_t> wifiDriverCallsConnected{0};	// Of the above, made while WIFIConnected (bug if not 0)
static std::atomic<uint32_t> wifiDisconnectEvents{0};		// WIFI_EVENT_STA_DISCONNECTED since boot (incl. roaming)
static std::atomic<uint32_t> wifiLastDisconnectReason{0};
static std::atomic<int64_t> wifiFirstIpUs{0};				// esp_timer time of the first IP address (0: none yet)
static wifi_storage_t wifiStorage = WIFI_STORAGE_FLASH;		// Last storage mode given to the driver (driver default: flash)

static EventGroupHandle_t wifiEventGroup = NULL;
#define WIFI_GOT_IP_BIT BIT0					// The active STA settings got an IP (never cleared: settings are only replaced while it is not set)
#define WIFI_STA_STOPPED_BIT BIT1				// WIFI_EVENT_STA_STOP was processed (after the default esp_netif handler)
#define WIFI_STOP_EVENT_TIMEOUT_MS 30000		// Longer than the 5s delay of the disconnect handler

esp_netif_t *my_sta;


void strinttoip4(const char *ip, int &a, int &b, int &c, int &d) {
    std::string zw = std::string(ip);
    std::stringstream s(zw);
    char ch; //to temporarily store the '.'
    s >> a >> ch >> b >> ch >> c >> ch >> d;
}


std::string BssidToString(const char* c) {
	char cBssid[25];
	sprintf(cBssid, "%02x:%02x:%02x:%02x:%02x:%02x", c[0], c[1], c[2], c[3], c[4], c[5]);
	return std::string(cBssid);
}


#ifdef WLAN_USE_MESH_ROAMING
/* rrm ctx */
int rrm_ctx = 0;

static inline uint32_t WPA_GET_LE32(const uint8_t *a)
{
	return ((uint32_t) a[3] << 24) | (a[2] << 16) | (a[1] << 8) | a[0];
}


#ifndef WLAN_EID_MEASURE_REPORT
#define WLAN_EID_MEASURE_REPORT 39
#endif
#ifndef MEASURE_TYPE_LCI
#define MEASURE_TYPE_LCI 9
#endif
#ifndef MEASURE_TYPE_LOCATION_CIVIC
#define MEASURE_TYPE_LOCATION_CIVIC 11
#endif
#ifndef WLAN_EID_NEIGHBOR_REPORT
#define WLAN_EID_NEIGHBOR_REPORT 52
#endif
#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif


#define MAX_NEIGHBOR_LEN 512
static char * get_btm_neighbor_list(uint8_t *report, size_t report_len)
{
	size_t len = 0;
	const uint8_t *data;
	int ret = 0;

	/*
	 * Neighbor Report element (IEEE P802.11-REVmc/D5.0)
	 * BSSID[6]
	 * BSSID Information[4]
	 * Operating Class[1]
	 * Channel Number[1]
	 * PHY Type[1]
	 * Optional Subelements[variable]
	 */
	#define NR_IE_MIN_LEN (ETH_ALEN + 4 + 1 + 1 + 1)

	if (!report || report_len == 0) {
		ESP_LOGD(TAG, "Roaming: RRM neighbor report is not valid");
		return NULL;
	}

	char *buf = (char*) calloc(1, MAX_NEIGHBOR_LEN);
	data = report;

	while (report_len >= 2 + NR_IE_MIN_LEN) {
		const uint8_t *nr;
		char lci[256 * 2 + 1];
		char civic[256 * 2 + 1];
		uint8_t nr_len = data[1];
		const uint8_t *pos = data, *end;

		if (pos[0] != WLAN_EID_NEIGHBOR_REPORT ||
		    nr_len < NR_IE_MIN_LEN) {
			ESP_LOGD(TAG, "Roaming CTRL: Invalid Neighbor Report element: id=%u len=%u",
					data[0], nr_len);
			ret = -1;
			goto cleanup;
		}

		if (2U + nr_len > report_len) {
			ESP_LOGD(TAG, "Roaming CTRL: Invalid Neighbor Report element: id=%u len=%u nr_len=%u",
					data[0], report_len, nr_len);
			ret = -1;
			goto cleanup;
		}
		pos += 2;
		end = pos + nr_len;

		nr = pos;
		pos += NR_IE_MIN_LEN;

		lci[0] = '\0';
		civic[0] = '\0';
		while (end - pos > 2) {
			uint8_t s_id, s_len;

			s_id = *pos++;
			s_len = *pos++;
			if (s_len > end - pos) {
				ret = -1;
				goto cleanup;
			}
			if (s_id == WLAN_EID_MEASURE_REPORT && s_len > 3) {
				/* Measurement Token[1] */
				/* Measurement Report Mode[1] */
				/* Measurement Type[1] */
				/* Measurement Report[variable] */
				switch (pos[2]) {
					case MEASURE_TYPE_LCI:
						if (lci[0])
							break;
						memcpy(lci, pos, s_len);
						break;
					case MEASURE_TYPE_LOCATION_CIVIC:
						if (civic[0])
							break;
						memcpy(civic, pos, s_len);
						break;
				}
			}

			pos += s_len;
		}
				
		ESP_LOGI(TAG, "Roaming: RMM neighbor report bssid=" MACSTR
				" info=0x%x op_class=%u chan=%u phy_type=%u%s%s%s%s",
				MAC2STR(nr), WPA_GET_LE32(nr + ETH_ALEN),
				nr[ETH_ALEN + 4], nr[ETH_ALEN + 5],
				nr[ETH_ALEN + 6],
				lci[0] ? " lci=" : "", lci,
				civic[0] ? " civic=" : "", civic);

		
		LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: RMM neighbor report BSSID: " + BssidToString((char*)nr) + 
		                                        ", Channel: " + std::to_string(nr[ETH_ALEN + 5]));

		/* neighbor start */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, " neighbor=");
		/* bssid */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, MACSTR, MAC2STR(nr));
		/* , */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, ",");
		/* bssid info */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, "0x%04x", WPA_GET_LE32(nr + ETH_ALEN));
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, ",");
		/* operating class */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, "%u", nr[ETH_ALEN + 4]);
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, ",");
		/* channel number */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, "%u", nr[ETH_ALEN + 5]);
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, ",");
		/* phy type */
		len += snprintf(buf + len, MAX_NEIGHBOR_LEN - len, "%u", nr[ETH_ALEN + 6]);
		/* optional elements, skip */

		data = end;
		report_len -= 2 + nr_len;
	}

cleanup:
	if (ret < 0) {
		free(buf);
		buf = NULL;
	}
	return buf;
}


void neighbor_report_recv_cb(void *ctx, const uint8_t *report, size_t report_len)
{
	int *val = (int*) ctx;
	uint8_t *pos = (uint8_t *)report;
	int cand_list = 0;
	int ret;

	if (!report) {
		ESP_LOGD(TAG, "Roaming: Neighbor report is null");
		return;
	}
	if (*val != rrm_ctx) {
		ESP_LOGE(TAG, "Roaming: rrm_ctx value didn't match, not initiated by us");
		return;
	}
	/* dump report info */
	ESP_LOGD(TAG, "Roaming: RRM neighbor report len=%d", report_len);
	ESP_LOG_BUFFER_HEXDUMP(TAG, pos, report_len, ESP_LOG_DEBUG);

	/* create neighbor list */
	char *neighbor_list = get_btm_neighbor_list(pos + 1, report_len - 1);

	/* In case neighbor list is not present issue a scan and get the list from that */
	if (!neighbor_list) {
		/* issue scan */
		wifi_scan_config_t params;
		memset(&params, 0, sizeof(wifi_scan_config_t));
		if (esp_wifi_scan_start(&params, true) < 0) {
			goto cleanup;
		}
		/* cleanup from net802.11 */
		uint16_t number = 1;
		wifi_ap_record_t ap_records;
		esp_wifi_scan_get_ap_records(&number, &ap_records);
		cand_list = 1;
	}
	/* send AP btm query requesting to roam depending on candidate list of AP */
	// btm_query_reasons: https://github.com/espressif/esp-idf/blob/release/v4.4/components/wpa_supplicant/esp_supplicant/include/esp_wnm.h
	ret = esp_wnm_send_bss_transition_mgmt_query(REASON_FRAME_LOSS, neighbor_list, cand_list);	// query reason 16 -> LOW RSSI --> (btm_query_reason)16
	ESP_LOGD(TAG, "neighbor_report_recv_cb retval - bss_transisition_query: %d", ret);

cleanup:
	if (neighbor_list)
		free(neighbor_list);
}


static void esp_bss_rssi_low_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
	int retval = -1;
	wifi_event_bss_rssi_low_t *event = (wifi_event_bss_rssi_low_t*) event_data;
	int rssi_threshold;
	{
		std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
		rssi_threshold = wlan_config.rssi_threshold;
	}

	LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming Event: RSSI " + std::to_string(event->rssi) + 
								" < RSSI_Threshold " + std::to_string(rssi_threshold));

	/* If RRM is supported, call RRM and then send BTM query to AP */
	if (esp_rrm_is_rrm_supported_connection() && esp_wnm_is_btm_supported_connection()) 
	{
		/* Lets check channel conditions */
		rrm_ctx++;

		retval = esp_rrm_send_neighbor_rep_request(neighbor_report_recv_cb, &rrm_ctx);
		ESP_LOGD(TAG, "esp_rrm_send_neighbor_rep_request retval: %d", retval);
		if (retval == 0)
			LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: RRM + BTM query sent");
		else
			ESP_LOGD(TAG, "esp_rrm_send_neighbor_rep_request retval: %d", retval);
	}

	/* If RRM is not supported or RRM request failed, send directly BTM query to AP */
	if (retval < 0 && esp_wnm_is_btm_supported_connection()) 
	{
		// btm_query_reasons: https://github.com/espressif/esp-idf/blob/release/v4.4/components/wpa_supplicant/esp_supplicant/include/esp_wnm.h
		retval = esp_wnm_send_bss_transition_mgmt_query(REASON_FRAME_LOSS, NULL, 0);	// query reason 16 -> LOW RSSI --> (btm_query_reason)16
		ESP_LOGD(TAG, "esp_wnm_send_bss_transition_mgmt_query retval: %d", retval);
		if (retval == 0)
			LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: BTM query sent");
		else
			ESP_LOGD(TAG, "esp_wnm_send_bss_transition_mgmt_query retval: %d", retval);
	}
}


void printRoamingFeatureSupport(void) 
{
	if (esp_rrm_is_rrm_supported_connection())
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Roaming: RRM (802.11k) supported by AP");
	else
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Roaming: RRM (802.11k) NOT supported by AP");

	if (esp_wnm_is_btm_supported_connection())
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Roaming: BTM (802.11v) supported by AP");
	else
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Roaming: BTM (802.11v) NOT supported by AP");
}


#ifdef WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES
void wifiRoamingQuery(void) 
{
	/* Query only if WIFI is connected and feature is supported by AP */
	if (WIFIConnected && (esp_rrm_is_rrm_supported_connection() || esp_wnm_is_btm_supported_connection())) {
		/* Client is allowed to send query to AP for roaming request if RSSI is lower than threshold */
		/* Note 1: Set RSSI threshold funtion needs to be called to trigger WIFI_EVENT_STA_BSS_RSSI_LOW */
		/* Note 2: Additional querys will be sent after flow round is finshed --> server_tflite.cpp - function "task_autodoFlow" */
		/* Note 3: RSSI_Threshold = 0 --> Disable client query by application (WebUI parameter) */
		int rssi_threshold;
		{
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			rssi_threshold = wlan_config.rssi_threshold;
		}
		
		if (rssi_threshold != 0 && get_WIFI_RSSI() != -127 && (get_WIFI_RSSI() < rssi_threshold))
			esp_wifi_set_rssi_threshold(rssi_threshold);
	}
}
#endif // WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES
#endif // WLAN_USE_MESH_ROAMING


#ifdef WLAN_USE_ROAMING_BY_SCANNING
std::string getAuthModeName(const wifi_auth_mode_t auth_mode)
{
	std::string AuthModeNames[] = {"OPEN", "WEP", "WPA PSK", "WPA2 PSK", "WPA WPA2 PSK", "WPA2 ENTERPRISE",
                                   "WPA3 PSK", "WPA2 WPA3 PSK", "WAPI_PSK", "MAX"};
    return AuthModeNames[auth_mode];
}


void wifi_scan(void)
{
    wifi_scan_config_t wifi_scan_config;
    memset(&wifi_scan_config, 0, sizeof(wifi_scan_config));

    std::string ssid = getSSID();                   // Copy: wlan_config may change in another task
    wifi_scan_config.ssid = (uint8_t*)ssid.c_str(); // only scan for configured SSID
    wifi_scan_config.show_hidden = true;            // scan also hidden SSIDs
	wifi_scan_config.channel = 0;                   // scan all channels

    esp_wifi_scan_start(&wifi_scan_config, true);   // not using event handler SCAN_DONE by purpose to keep SYS_EVENT heap smaller 
                                                    // and the calling task task_autodoFlow is after scan is finish in wait state anyway
                                                    // Scan duration: ca. (120ms + 30ms) * Number of channels -> ca. 1,5 - 2s

    uint16_t max_number_of_ap_found = 10;           // max. number of APs, value will be updated by function "esp_wifi_scan_get_ap_num"
	esp_wifi_scan_get_ap_num(&max_number_of_ap_found); // get actual found APs
    wifi_ap_record_t* wifi_ap_records = new wifi_ap_record_t[max_number_of_ap_found]; // Allocate necessary record datasets
	if (wifi_ap_records == NULL) {
		esp_wifi_scan_get_ap_records(0, NULL); // free internal heap
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "wifi_scan: Failed to allocate heap for wifi_ap_records");
		return;
	}
	else {
    	if (esp_wifi_scan_get_ap_records(&max_number_of_ap_found, wifi_ap_records) != ESP_OK) { // Retrieve results (and free internal heap)
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "wifi_scan: esp_wifi_scan_get_ap_records: Error retrieving datasets");
			delete[] wifi_ap_records;
			return;
		}
	}

	wifi_ap_record_t currentAP;
	esp_wifi_sta_get_ap_info(&currentAP);

	LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: Current AP BSSID=" + BssidToString((char*)currentAP.bssid));
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: Scan completed, APs found with configured SSID: " + std::to_string(max_number_of_ap_found));
    for (int i = 0; i < max_number_of_ap_found; i++) {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: " + std::to_string(i+1) +
                                                ": SSID=" + std::string((char*)wifi_ap_records[i].ssid) +
                                                ", BSSID=" + BssidToString((char*)wifi_ap_records[i].bssid) + 
                                                ", RSSI=" + std::to_string(wifi_ap_records[i].rssi) + 
                                                ", CH=" + std::to_string(wifi_ap_records[i].primary) + 
                                                ", AUTH=" + getAuthModeName(wifi_ap_records[i].authmode));
		if (wifi_ap_records[i].rssi > (currentAP.rssi + 5) && // RSSI is better than actual RSSI + 5 --> Avoid switching to AP with roughly same RSSI
           (strcmp(BssidToString((char*)wifi_ap_records[i].bssid).c_str(), BssidToString((char*)currentAP.bssid).c_str()) != 0))
        {
			APWithBetterRSSI = true;
        }
	}
	delete[] wifi_ap_records;
}


void wifiRoamByScanning(void)
{
	int rssi_threshold;
	{
		std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
		rssi_threshold = wlan_config.rssi_threshold;
	}

	if (rssi_threshold != 0 && get_WIFI_RSSI() != -127 && (get_WIFI_RSSI() < rssi_threshold)) {
		LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: Start scan of all channels for SSID " + getSSID());
		wifi_scan();

		if (APWithBetterRSSI) {
			APWithBetterRSSI = false;
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Roaming: AP with better RSSI in range, disconnecting to switch AP...");
			esp_wifi_disconnect();
		} 
		else {
			LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Roaming: Scan completed, stay on current AP");
		}
	}
}
#endif // WLAN_USE_ROAMING_BY_SCANNING


/* Copies: wlan_config may change in another task (SD card -> flash fallback, IP_EVENT_STA_GOT_IP) */
std::string getIPAddress()
{
	std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
	return wlan_config.ipaddress;
}


std::string getSSID()
{
	std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
	return wlan_config.ssid;
}


std::string getHostname()
{
	std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
	return wlan_config.hostname;
}


static void event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) 
	{
        WIFIConnected = false;
		/* A reconfiguration (wifi_fallback_from_card) stops and starts the driver: events of the old settings are
		 * queued before this one, so from here on automatic reconnects are fine again */
		WIFIReconfiguring = false;
        esp_wifi_connect();
    }
	else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_STOP)
	{
		/* This handler is registered after the default handlers of esp_netif (esp_netif_create_default_wifi_sta), and the
		 * event loop calls handlers in the order of registration: the default handler already reset the IP settings */
		if (wifiEventGroup != NULL)
			xEventGroupSetBits(wifiEventGroup, WIFI_STA_STOPPED_BIT);
	}
	else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) 
	{
		/* Disconnect reason: https://github.com/espressif/esp-idf/blob/d825753387c1a64463779bbd2369e177e5d59a79/components/esp_wifi/include/esp_wifi_types.h */
		wifi_event_sta_disconnected_t *disconn = (wifi_event_sta_disconnected_t *)event_data;
		wifiDisconnectEvents++;
		wifiLastDisconnectReason = disconn->reason;
		if (disconn->reason == WIFI_REASON_ROAMING) {
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Disconnected (" + std::to_string(disconn->reason) + ", Roaming 802.11kv)");
			// --> no reconnect neccessary, it should automatically reconnect to new AP
		}
		else {
			WIFIConnected = false;
			if (disconn->reason == WIFI_REASON_NO_AP_FOUND) {
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Disconnected (" + std::to_string(disconn->reason) + ", No AP)");
				StatusLED(WLAN_CONN, 1, false);
			}
			else if (disconn->reason == WIFI_REASON_AUTH_EXPIRE ||
					 disconn->reason == WIFI_REASON_AUTH_FAIL || 
					 disconn->reason == WIFI_REASON_NOT_AUTHED ||
					 disconn->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || 
					 disconn->reason == WIFI_REASON_HANDSHAKE_TIMEOUT) {
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Disconnected (" + std::to_string(disconn->reason) + ", Auth fail)");
				StatusLED(WLAN_CONN, 2, false);
			}
			else if (disconn->reason == WIFI_REASON_BEACON_TIMEOUT) {
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Disconnected (" + std::to_string(disconn->reason) + ", Timeout)");
				StatusLED(WLAN_CONN, 3, false);
			}
			else {
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Disconnected (" + std::to_string(disconn->reason) + ")");
				StatusLED(WLAN_CONN, 4, false);
			}
			WIFIReconnectCnt++;
			if (!WIFIReconfiguring)
				esp_wifi_connect(); // Try to connect again
		}

		if (WIFIReconnectCnt >= 10) {
			WIFIReconnectCnt = 0;
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Disconnected, multiple reconnect attempts failed (" + 
													 std::to_string(disconn->reason) + "), retrying after 5s");
			vTaskDelay(pdMS_TO_TICKS(5000)); // Delay between the reconnections
		}
	}	
	else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) 
	{
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Connected to: " + getSSID() + ", RSSI: " + 
												std::to_string(get_WIFI_RSSI()));

		#ifdef WLAN_USE_MESH_ROAMING	
			printRoamingFeatureSupport();

			#ifdef WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES
			// wifiRoamingQuery();	// Avoid client triggered query during processing flow (reduce risk of heap shortage). Request will be triggered at the end of every round anyway
			#endif //WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES
			
		#endif //WLAN_USE_MESH_ROAMING
	}	
	else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) 
	{
        WIFIConnected = true;
		WIFIReconnectCnt = 0;
		int64_t noIp = 0;
		wifiFirstIpUs.compare_exchange_strong(noIp, esp_timer_get_time());

		ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
		std::string ipaddress = std::string(ip4addr_ntoa((const ip4_addr*) &event->ip_info.ip));
		{
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			wlan_config.ipaddress = ipaddress;
		}
		/* "Got an IP" for the SD card WiFi settings import. With a static IP the driver posts this event right after
		 * the association (no DHCP): it proves SSID + password, not the static IP settings. Accepted. */
		if (wifiEventGroup != NULL)
			xEventGroupSetBits(wifiEventGroup, WIFI_GOT_IP_BIT);
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Assigned IP: " + ipaddress);

		#ifdef ENABLE_MQTT
            if (getMQTTisEnabled()) {
                vTaskDelay(pdMS_TO_TICKS(5000)); 
                MQTT_Init();    // Init when WIFI is getting connected    
            }
        #endif //ENABLE_MQTT   
	}
}


/* Static IP (all of ip, gateway, netmask set) or DHCP for the STA interface, from cfg */
static esp_err_t wifi_apply_ip_config(const struct wlan_config &cfg, bool reconfigure)
{
	esp_err_t retval = ESP_OK;

    if (!cfg.ipaddress.empty() && !cfg.gateway.empty() && !cfg.netmask.empty())
    {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Manual interface config -> IP: " + cfg.ipaddress + ", Gateway: " + 
												cfg.gateway + ", Netmask: " + cfg.netmask);
		retval = esp_netif_dhcpc_stop(my_sta);	// Stop DHCP service
		if (retval != ESP_OK && retval != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_netif_dhcpc_stop: Error: "  + std::to_string(retval));
		}

        esp_netif_ip_info_t ip_info;
        int a, b, c, d;
        strinttoip4(cfg.ipaddress.c_str(), a, b, c, d);
        IP4_ADDR(&ip_info.ip, a, b, c, d);	// Set static IP address

        strinttoip4(cfg.gateway.c_str(), a, b, c, d);
        IP4_ADDR(&ip_info.gw, a, b, c, d);	// Set gateway

        strinttoip4(cfg.netmask.c_str(), a, b, c, d);
        IP4_ADDR(&ip_info.netmask, a, b, c, d);	// Set netmask

        retval = esp_netif_set_ip_info(my_sta, &ip_info);	// Set static IP configuration
		if (retval != ESP_OK) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_netif_set_ip_info: Error: "  + std::to_string(retval));
			return retval;
		}

		std::string dns = cfg.dns;
        if (dns.empty()) {
			LogFile.WriteToFile(ESP_LOG_INFO, TAG, "No DNS server, use gateway");
			dns = cfg.gateway;
		} 
		else {
			LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Manual interface config -> DNS: " + dns);
		}
     
        esp_netif_dns_info_t dns_info;
        ip4_addr_t ip;
        ip.addr = esp_ip4addr_aton(dns.c_str());
        ip_addr_set_ip4_u32(&dns_info.ip, ip.addr);

        retval = esp_netif_set_dns_info(my_sta, ESP_NETIF_DNS_MAIN, &dns_info);
		if (retval != ESP_OK) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_netif_set_dns_info: Error: "  + std::to_string(retval));
			return retval;
		}
    }
	else {
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Automatic interface config --> Use DHCP service");
		if (reconfigure) {	// Previous settings may have used a static IP. Driver stopped: DHCP starts at the next connection
			retval = esp_netif_dhcpc_start(my_sta);
			if (retval != ESP_OK && retval != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
				LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_netif_dhcpc_start: Error: "  + std::to_string(retval));
				return retval;
			}
		}
	}

	return ESP_OK;
}


/* STA settings (SSID, password, scan + roaming options) from cfg to the WiFi driver */
static esp_err_t wifi_apply_sta_config(const struct wlan_config &cfg)
{
    wifi_config_t wifi_config = { };

	wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;		// Scan all channels instead of stopping after first match
	wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;	// Sort by signal strength and keep up to 4 best APs
	//wifi_config.sta.failure_retry_cnt = 3;					// IDF version 5.0 will support this

	#ifdef WLAN_USE_MESH_ROAMING
	wifi_config.sta.rm_enabled = 1;		 // 802.11k (Radio Resource Management)
	wifi_config.sta.btm_enabled = 1;	 // 802.11v (BSS Transition Management)
	//wifi_config.sta.mbo_enabled = 1;	 // Multiband Operation (better use of Wi-Fi network resources in roaming decisions) -> not activated to save heap
	wifi_config.sta.pmf_cfg.capable = 1; // 802.11w (Protected Management Frame, activated by default if other device also advertizes PMF capability)
	//wifi_config.sta.ft_enabled = 1;	 // 802.11r (BSS Fast Transition) -> Upcoming IDF version 5.0 will support 11r
	#endif

	// wifi_config is zeroed; no terminating zero needed for a 32 character SSID / 64 character password (driver limits)
    memcpy(wifi_config.sta.ssid, cfg.ssid.c_str(), std::min(cfg.ssid.length(), sizeof(wifi_config.sta.ssid)));
    memcpy(wifi_config.sta.password, cfg.password.c_str(), std::min(cfg.password.length(), sizeof(wifi_config.sta.password)));

    wifiSetConfigCalls++;
	if (WIFIConnected)
		wifiDriverCallsConnected++;
    esp_err_t retval = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
	mbedtls_platform_zeroize(&wifi_config, sizeof(wifi_config));	// Holds the WiFi password
	if (retval != ESP_OK) {
		if (retval == ESP_ERR_WIFI_PASSWORD) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_set_config: SSID password invalid! Error: " + std::to_string(retval));
		}
		else {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_set_config: Error: "  + std::to_string(retval));
		}
	}
	return retval;
}


/* Where esp_wifi_set_config() keeps the STA settings: settings from the SD card are on trial (not imported yet), and
 * unconfirmed flash settings (setup access point form, read-only card copy) never connected yet: keep them in RAM so the
 * settings the driver stored in NVS (last good ones, fallback of rule 3) are not overwritten.
 * Only call while the station is not started (before esp_wifi_start, or after esp_wifi_stop). esp_wifi_set_storage is
 * only called when the mode changes: settings stored in flash (confirmed flash copy, driver settings) need no call at
 * all, as in stock v16.1.0 (driver default WIFI_STORAGE_FLASH). Proven settings that ran in RAM this boot reach the
 * driver's NVS at the next boot (applied with WIFI_STORAGE_FLASH before esp_wifi_start), never while connected. */
static esp_err_t wifi_apply_storage(WlanConfigSource source)
{
	bool onTrial = (source == WLAN_CONFIG_SOURCE_CARD) || ((source == WLAN_CONFIG_SOURCE_FLASH) && wlanFlashCopyUnconfirmed);
	wifi_storage_t storage = onTrial ? WIFI_STORAGE_RAM : WIFI_STORAGE_FLASH;
	if (storage == wifiStorage)
		return ESP_OK;

	wifiSetStorageCalls++;
	if (WIFIConnected)
		wifiDriverCallsConnected++;
	esp_err_t retval = esp_wifi_set_storage(storage);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_set_storage: Error: "  + std::to_string(retval));
	}
	else {
		wifiStorage = storage;
	}
	return retval;
}


static void wifi_apply_hostname(const std::string &hostname)
{
    if (!hostname.empty())
    {
        esp_err_t retval = esp_netif_set_hostname(my_sta, hostname.c_str());
        if(retval != ESP_OK ) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to set hostname! Error: " + std::to_string(retval));
        }
        else {
			LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Set hostname to: " + hostname);
        }

		if (!mdnsStarted && !mdnsDiagOff) {
			//initialize mDNS service
			retval = mdns_init();
			if (retval != ESP_OK) {
				LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mdns_init failed! Error: "  + std::to_string(retval));
			}
			else {
				mdnsStarted = true;
			}
		}
		if (mdnsStarted) {
			//set mdns hostname
			retval = mdns_hostname_set(hostname.c_str());
			if (retval != ESP_OK) {
				LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mdns_hostname_set failed! Error: "  + std::to_string(retval));
			}
		}
    }
}


static bool wifiGotIP(void)
{
	return (wifiEventGroup != NULL) && ((xEventGroupGetBits(wifiEventGroup) & WIFI_GOT_IP_BIT) != 0);
}


static std::string wifi_source_name(WlanConfigSource source)
{
	switch (source) {
		case WLAN_CONFIG_SOURCE_CARD:	return "the SD card (" WLAN_CONFIG_FILE_CARD ")";
		case WLAN_CONFIG_SOURCE_FLASH:	return "flash (" WLAN_CONFIG_FILE ")";
		case WLAN_CONFIG_SOURCE_DRIVER:	return "the WiFi driver, SSID: " + driverStoredSSID;
		default:						return "nowhere";
	}
}


/* WiFi settings to fall back to from the active ones (from = their source): the flash copy (only from the SD card
 * settings), else the settings the WiFi driver had stored before this boot. requireDifferent: the driver settings must
 * differ in SSID or password from the active ones (identical ones can't connect either). Returns false if there is
 * nothing to fall back to. Hostname and RSSI threshold of the driver fallback, and the HTTP credentials if the
 * fallback has none, come from the active settings: never fall back to "no authentication". */
static bool wifi_get_fallback(WlanConfigSource from, const struct wlan_config &active, bool requireDifferent,
							  struct wlan_config &fallback, WlanConfigSource &fallbackSource)
{
	auto cfgHeap = std::make_unique<struct wlan_config>();	// Defaults (DHCP). Heap: runs on the main task (wifi_init_sta)
	struct wlan_config &cfg = *cfgHeap;

	if ((from == WLAN_CONFIG_SOURCE_CARD) && FileExists(WLAN_CONFIG_FILE) && (LoadWlanFromFile(WLAN_CONFIG_FILE, cfg) == 0)) {
		fallbackSource = WLAN_CONFIG_SOURCE_FLASH;
	}
	else if ((from != WLAN_CONFIG_SOURCE_DRIVER) && !driverStoredSSID.empty() &&
			 (!requireDifferent || (driverStoredSSID != active.ssid) || (driverStoredPassword != active.password))) {
		cfg.ssid = driverStoredSSID;
		cfg.password = driverStoredPassword;
		cfg.hostname = active.hostname;	// The driver stores only SSID and password
		cfg.rssi_threshold = active.rssi_threshold;
		fallbackSource = WLAN_CONFIG_SOURCE_DRIVER;
	}
	else {
		return false;
	}

	if (cfg.http_username.empty() || cfg.http_password.empty()) {
		cfg.http_username = active.http_username;
		cfg.http_password = active.http_password;
		cfg.http_keys_present = active.http_keys_present;
	}

	fallback = cfg;
	return true;
}


/* Start the WiFi driver again with the active settings after esp_wifi_stop() (their STA config is still in the driver) */
static void wifi_restart_active(const struct wlan_config &active, WlanConfigSource activeSource)
{
	wifi_apply_ip_config(active, true);	// The stop reset the IP settings (static IP)
	wifi_apply_storage(activeSource);
	esp_err_t retval = esp_wifi_start();	// WIFI_EVENT_STA_START connects
	if (retval != ESP_OK) {
		WIFIReconfiguring = false;
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_start: Error: "  + std::to_string(retval));
	}
}


enum WlanSwitchResult {
	WLAN_SWITCH_DONE,		// The new settings are in use
	WLAN_SWITCH_GOT_IP,		// The active settings got an IP meanwhile: kept
	WLAN_SWITCH_FAILED		// The active settings are kept
};


/* Replace the running STA settings (active, activeSource) with cfg (newSource) while the driver is stopped:
 * no connect attempt or event of the old settings in between. Only call while WIFI_GOT_IP_BIT is not set. */
static WlanSwitchResult wifi_switch_settings(const struct wlan_config &active, WlanConfigSource activeSource,
											 const struct wlan_config &cfg, WlanConfigSource newSource)
{
	WIFIReconfiguring = true;	// Event handler must not reconnect with the old settings (cleared at WIFI_EVENT_STA_START)
	if (wifiGotIP()) {
		WIFIReconfiguring = false;
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings from " + wifi_source_name(activeSource) + " got an IP meanwhile, keeping them");
		return WLAN_SWITCH_GOT_IP;
	}

	xEventGroupClearBits(wifiEventGroup, WIFI_STA_STOPPED_BIT);
	esp_err_t retval = esp_wifi_stop();
	if (retval != ESP_OK) {		// Driver still runs (no WIFI_EVENT_STA_START will come): keep the active settings
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_stop: Error: "  + std::to_string(retval) + ", keeping the active WiFi settings");
		WIFIReconfiguring = false;
		esp_wifi_connect();		// A disconnect may have been ignored meanwhile
		return WLAN_SWITCH_FAILED;
	}

	/* esp_wifi_stop() only posts WIFI_EVENT_STA_STOP: its default handler resets the DHCP client status and the IP settings
	 * later, which would undo a static IP set now. Wait until it ran (WIFI_STA_STOPPED_BIT, see event_handler). Events are
	 * processed in order, so every event of the old settings posted before the stop (e.g. IP_EVENT_STA_GOT_IP) ran too. */
	EventBits_t bits = xEventGroupWaitBits(wifiEventGroup, WIFI_STA_STOPPED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(WIFI_STOP_EVENT_TIMEOUT_MS));
	if ((bits & WIFI_STA_STOPPED_BIT) == 0) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi stop event not processed in time, keeping the active WiFi settings");
		wifi_restart_active(active, activeSource);
		return WLAN_SWITCH_FAILED;
	}
	if (wifiGotIP()) {			// Got an IP just before the stop
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings from " + wifi_source_name(activeSource) + " got an IP meanwhile, keeping them");
		wifi_restart_active(active, activeSource);
		return WLAN_SWITCH_GOT_IP;
	}

	wifi_apply_storage(newSource);	// Settings from the SD card are on trial (RAM), all others get stored in NVS as usual

	retval = wifi_apply_sta_config(cfg);
	if (retval != ESP_OK) {			// Driver kept the active settings: go on with them
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi driver did not take the WiFi settings from " + wifi_source_name(newSource) +
												", keeping the active ones");
		wifi_restart_active(active, activeSource);
		return WLAN_SWITCH_FAILED;
	}

	retval = wifi_apply_ip_config(cfg, true);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to apply the IP settings from " + wifi_source_name(newSource) + ", going on anyway");
	}

	{
		std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
		wlan_config = cfg;
	}
	wlanConfigSource = newSource;

	wifi_apply_hostname(cfg.hostname);

	set_basic_auth_credentials(cfg.http_username, cfg.http_password);
	if (cfg.http_username.empty() || cfg.http_password.empty()) {
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No HTTP credentials configured, web interface and API run without authentication");
	}

	retval = esp_wifi_start();	// WIFI_EVENT_STA_START connects
	if (retval != ESP_OK) {
		WIFIReconfiguring = false;
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_start: Error: "  + std::to_string(retval));
	}
	return WLAN_SWITCH_DONE;
}


/* In the lwIP task (esp_netif_tcpip_exec): renew the DHCP lease now if the client holds one. */
static esp_err_t wifi_dhcp_renew_in_lwip(void *ctx)
{
	struct netif *netif = (struct netif *)ctx;
	if ((netif == NULL) || !dhcp_supplied_address(netif))	// Not bound (yet): the next DISCOVER / REQUEST carries the new name anyway
		return ESP_ERR_INVALID_STATE;
	return (dhcp_renew(netif) == ERR_OK) ? ESP_OK : ESP_FAIL;
}


/* A new hostname while connected: wifi_apply_hostname() changes mDNS at once and the name the DHCP client sends, but the
 * router only learns it with the next DHCP request (lease renewal, often hours away). With DHCP, renew the lease now:
 * the DHCP REQUEST carries the new name and the IP address stays (unlike esp_netif_dhcpc_stop() + start, which drops the
 * IP address and with it every open connection: web interface, MQTT). Most routers update the name on that renewal,
 * some only for a new lease (next reconnect or reboot). Nothing to do with a static IP (no DHCP). */
static void wifi_announce_hostname(void)
{
	esp_netif_dhcp_status_t status;
	if ((my_sta == NULL) || (esp_netif_dhcpc_get_status(my_sta, &status) != ESP_OK) || (status != ESP_NETIF_DHCP_STARTED))
		return;

	esp_err_t retval = esp_netif_tcpip_exec(wifi_dhcp_renew_in_lwip, esp_netif_get_netif_impl(my_sta));
	if (retval == ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "DHCP lease renewed to announce the new hostname");
	}
	else {
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "DHCP lease not renewed (error " + std::to_string(retval) + "): the router learns the "
												"new hostname at the next lease renewal");
	}
}


/* Proven settings (card copy imported, unconfirmed flash copy confirmed) ran with WIFI_STORAGE_RAM this boot, so the
 * WiFi driver's NVS copy (rule 3 fallback) still holds the previous settings until the next boot, which applies the
 * flash copy (now confirmed) with WIFI_STORAGE_FLASH before esp_wifi_start() and so stores it in NVS. They are not given
 * to the driver again now: esp_wifi_set_storage / esp_wifi_set_config on a connected station (formerly done here) is not
 * something stock v16.1.0 ever does, and is the main suspect for heavy packet loss seen on a connected board. Nothing at runtime
 * reads the driver's NVS copy: the fallback uses driverStoredSSID (read at boot) and WlanDriverStaConfigStored() only
 * runs before wifi_init_sta(). */
static void wifi_log_proven_settings(void)
{
	LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Proven WiFi settings in flash: the WiFi driver stores them at the next boot");
}


void WlanSetUnconfirmedTimeoutHandler(void (*handler)(void))
{
	unconfirmedTimeoutHandler = handler;
}


#define WLAN_TASK_STACK_SIZE	(6 * 1024)	// task_wlan_unconfirmed, task_wlan_card_import, task_wlan_diag

/* Once, when the task's work is done: stack headroom for the bench (bytes never used) */
__attribute__((noinline)) static void wlan_log_task_stack(const char *task)
{
	LogFile.WriteToFile(ESP_LOG_INFO, TAG, std::string(task) + " task stack: " + std::to_string(uxTaskGetStackHighWaterMark(NULL)) +
										   " of " + std::to_string(WLAN_TASK_STACK_SIZE) + " bytes never used");
}


/* Runs while the flash copy holds unconfirmed WiFi settings (setup access point form, read-only card copy; marker in the
 * file, wlan_confirm.h). Once the flash settings get an IP address, the marker is removed: from then on they are never
 * given up for the setup access point (a router outage only delays the connection). If no settings get an IP address
 * within WLAN_UNCONFIRMED_AP_TIMEOUT_MS of boot, the handler set by WlanSetUnconfirmedTimeoutHandler() starts the setup
 * access point (softAP.cpp: reboot into it). An IP address got with other settings (SD card copy, which the import then
 * puts into flash confirmed, or the WiFi driver's) ends the task without either. */
static void task_wlan_unconfirmed(void *pvParameter)
{
	for (;;) {
		int64_t msSinceBoot = esp_timer_get_time() / 1000;
		bool gotIP = wifiGotIP();
		/* The source does not change once an IP address is there (settings are only switched without one) */
		WlanConfigSource source = wlanConfigSource;
		WlanUnconfirmedStep step = WlanUnconfirmedDecide(wlanFlashCopyUnconfirmed, gotIP, source == WLAN_CONFIG_SOURCE_FLASH,
														 msSinceBoot, WLAN_UNCONFIRMED_AP_TIMEOUT_MS);
		if (step == WLAN_UNCONFIRMED_WAIT) {
			int64_t waitMs = WlanUnconfirmedWaitMs(msSinceBoot, WLAN_UNCONFIRMED_AP_TIMEOUT_MS);
			xEventGroupWaitBits(wifiEventGroup, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(waitMs) + 1);
			continue;
		}

		if (step == WLAN_UNCONFIRMED_CONFIRM) {
			if (ConfirmWlanFlashCopy() == 1)
				wifi_log_proven_settings();
		}
		else if (step == WLAN_UNCONFIRMED_START_AP) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unconfirmed WiFi settings (" + wifi_source_name(source) + ") got no IP address within " +
													std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) + " minutes of boot");
			MarkWlanFlashCopyTried();	// Setup form settings had their try: a read-only card wlan.ini may replace them now
			if (unconfirmedTimeoutHandler != NULL)
				unconfirmedTimeoutHandler();	// Does not return if it reboots
			else
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No setup access point in this firmware: keep trying");
		}
		else if (gotIP && (source == WLAN_CONFIG_SOURCE_DRIVER) && wlanFlashCopyUnconfirmed) {
			/* (With the SD card settings, task_wlan_card_import puts them into flash, confirmed) */
			LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Connected with the WiFi settings from " + wifi_source_name(source) +
												   ", the unconfirmed ones in flash stay unconfirmed");
		}
		break;
	}

	wlan_log_task_stack("wlan_unconfirmed");
	vTaskDelete(NULL);
}


/* After the import: hostname / RSSI threshold changes written to the SD card copy while it was on trial came into flash
 * with it. Apply them now (no reboot follows the import). */
static void wifi_apply_imported_settings(void)
{
	struct wlan_config imported;
	if (LoadWlanFromFile(WLAN_CONFIG_FILE, imported, false) != 0)
		return;

	struct wlan_config active;
	{
		std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
		active = wlan_config;
		wlan_config.hostname = imported.hostname;
		wlan_config.rssi_threshold = imported.rssi_threshold;
	}

	if (imported.rssi_threshold != active.rssi_threshold) {
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "RSSI threshold of the imported WiFi settings in use: " + std::to_string(imported.rssi_threshold));
	}
	if (imported.hostname != active.hostname) {
		wifi_apply_hostname(imported.hostname);
		wifi_announce_hostname();
	}
	/* The IP address of active is the one in use (DHCP): not compared */
	if ((imported.ssid != active.ssid) || (imported.password != active.password) || (imported.gateway != active.gateway) ||
		(imported.netmask != active.netmask) || (imported.dns != active.dns) ||
		(imported.http_username != active.http_username) || (imported.http_password != active.http_password)) {
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings changed on the SD card while in use: the imported ones are used after the next reboot");
	}
}


/* Overwrites a string's characters (the full capacity) with zeros before it gets freed: it may hold a password */
static void wlan_wipe_string(std::string &str)
{
	if (str.capacity() > 0)
		mbedtls_platform_zeroize(&str[0], str.capacity());	// &str[0]: writable buffer, capacity() chars (excl. the terminator)
	str.clear();
	str.shrink_to_fit();
}


/* Runs while the WiFi settings from the SD card are not imported yet: imports them into flash once they get an IP.
 * Without an IP in time it switches to the fallback settings, and back to the SD card settings if the fallback gets
 * no IP either (e.g. the router boots slower than the timeout after a power cut), until one of them gets an IP. */
static void task_wlan_card_import(void *pvParameter)
{
	/* The wlan_config structs on the heap, not this task's stack. vTaskDelete(NULL) below never returns, so cardHeap
	 * gets wiped and freed explicitly before it, else it leaks with the WiFi password in it */
	auto cardHeap = std::make_unique<struct wlan_config>();
	struct wlan_config &card = *cardHeap;
	{
		std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
		card = wlan_config;
	}

	TickType_t timeout = pdMS_TO_TICKS(WLAN_CARD_CONNECT_TIMEOUT_MS);
	for (;;) {
		EventBits_t bits = xEventGroupWaitBits(wifiEventGroup, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE, timeout);
		if ((bits & WIFI_GOT_IP_BIT) != 0)
			break;

		WlanConfigSource source = wlanConfigSource;
		auto activeHeap = std::make_unique<struct wlan_config>();
		struct wlan_config &active = *activeHeap;
		{
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			active = wlan_config;
		}

		if (source == WLAN_CONFIG_SOURCE_CARD) {
			auto fallbackHeap = std::make_unique<struct wlan_config>();
			struct wlan_config &fallback = *fallbackHeap;
			WlanConfigSource fallbackSource;
			if (!wifi_get_fallback(WLAN_CONFIG_SOURCE_CARD, active, true, fallback, fallbackSource)) {
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from SD card (" WLAN_CONFIG_FILE_CARD ") did not connect yet "
														"and no other WiFi settings available, keep trying");
				timeout = portMAX_DELAY;
				continue;
			}
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from SD card (" WLAN_CONFIG_FILE_CARD ") did not connect yet, "
													"falling back to the WiFi settings from " + wifi_source_name(fallbackSource) +
													" (SD card file left as is)");
			wifi_switch_settings(active, source, fallback, fallbackSource);
		}
		else {
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from " + wifi_source_name(source) + " did not connect within " +
													std::to_string(WLAN_FALLBACK_CONNECT_TIMEOUT_MS / 60000) + " minutes, "
													"trying the WiFi settings from SD card (" WLAN_CONFIG_FILE_CARD ") again");
			wifi_switch_settings(active, source, card, WLAN_CONFIG_SOURCE_CARD);
		}
		timeout = pdMS_TO_TICKS(WLAN_FALLBACK_CONNECT_TIMEOUT_MS);
	}

	if (wlanConfigSource == WLAN_CONFIG_SOURCE_CARD) {	// Got an IP with the SD card settings
		/* Writing work in this task (the card copy is overwritten and deleted): its card reads, part of the
		 * FatFS writes, may wait up to 30 s for a busy card instead of failing the scrub partway (sd_partitions.h) */
		SdLongWaitScope long_wait;
		if (ImportWlanCardFile()) {
			wifi_log_proven_settings();
			wifi_apply_imported_settings();
		}
	}
	else {
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Connected with the WiFi settings from " + wifi_source_name(wlanConfigSource) +
												", the ones on the SD card get tried again at the next boot");
	}

	wlan_wipe_string(cardHeap->password);
	wlan_wipe_string(cardHeap->http_password);
	cardHeap.reset();

	wlan_log_task_stack("wlan_card_import");
	vTaskDelete(NULL);
}


/* ------------------------------------------------------------------------------------------------------------------
 * WiFi diagnostics (GET /api/v1/wifi, and one log line 60 s after the first IP address). Reads only, except
 * WlanSetPowerSave() (GET /api/v1/wifi?ps=...). No secrets: no SSID, password or BSSID. */

static const char *wifi_phy_mode_name(wifi_phy_mode_t mode)
{
	switch (mode) {
		case WIFI_PHY_MODE_LR:		return "LR";
		case WIFI_PHY_MODE_11B:		return "11b";
		case WIFI_PHY_MODE_11G:		return "11g";
		case WIFI_PHY_MODE_HT20:	return "11n HT20";
		case WIFI_PHY_MODE_HT40:	return "11n HT40";
		default:					return "other";
	}
}


static const char *wifi_ps_name(wifi_ps_type_t ps)
{
	switch (ps) {
		case WIFI_PS_NONE:		return "none";
		case WIFI_PS_MIN_MODEM:	return "min_modem";
		case WIFI_PS_MAX_MODEM:	return "max_modem";
		default:				return "unknown";
	}
}


static const char *wifi_second_chan_name(wifi_second_chan_t second)
{
	switch (second) {
		case WIFI_SECOND_CHAN_NONE:		return "none";
		case WIFI_SECOND_CHAN_ABOVE:	return "above";
		case WIFI_SECOND_CHAN_BELOW:	return "below";
		default:						return "unknown";
	}
}


static const char *wifi_bandwidth_name(wifi_bandwidth_t bw)
{
	switch (bw) {
		case WIFI_BW_HT20:	return "HT20";
		case WIFI_BW_HT40:	return "HT40";
		default:			return "other";
	}
}


/* Channel width in use, from the negotiated phy mode (esp_wifi_get_bandwidth() returns the configured width: the
 * driver default HT40 even when the AP runs 20 MHz, no secondary channel). */
static const char *wifi_phy_width_name(wifi_phy_mode_t mode)
{
	switch (mode) {
		case WIFI_PHY_MODE_11B:
		case WIFI_PHY_MODE_11G:		return "20 MHz (non-HT)";
		case WIFI_PHY_MODE_HT20:	return "HT20";
		case WIFI_PHY_MODE_HT40:	return "HT40";
		default:					return "unknown";
	}
}


struct WlanDiag {
	bool connected;
	int rssi;				// -127: not associated
	int channel;			// 0: unknown
	const char *apSecondChannel;	// HT secondary channel of the AP (esp_wifi_sta_get_ap_info), "unknown" if not associated
	const char *channelSecond;		// Secondary channel from esp_wifi_get_channel()
	int apPhy11b;			// -1: not associated
	int apPhy11g;
	int apPhy11n;
	const char *phyMode;
	const char *apModes;	// What the AP offers (b/g/n flags of its beacon)
	uint8_t protocols;		// esp_wifi_get_protocol bitmap (WIFI_PROTOCOL_11B 1, 11G 2, 11N 4, LR 8)
	const char *bandwidthConfigured;	// esp_wifi_get_bandwidth(WIFI_IF_STA): the configured width, not what is in use
	int bandwidthConfiguredRaw;			// Its wifi_bandwidth_t value (1 HT20, 2 HT40), -1: call failed
	const char *bandwidthGetResult;		// Result of esp_wifi_get_bandwidth()
	const char *bandwidthInUse;			// From the negotiated phy mode
	const char *ps;
	const char *psGetResult;	// Result of esp_wifi_get_ps() (diag_err_name: esp_err_to_name() has no names in this build)
	int psGetErr;
	int listenInterval;		// -1: unknown
	char countryCode[4];	// esp_wifi_get_country(): cc (printable characters only), "" if unknown
	int countrySchan;		// -1: unknown
	int countryNchan;
	int pmConfigured;		// esp_pm_get_configuration() succeeded: 1, else 0 (-1: CONFIG_PM_ENABLE off)
	int pmMaxFreqMhz;
	int pmMinFreqMhz;
	int pmLightSleep;
	int pmfCapable;
	int pmfRequired;
	uint32_t setConfigCalls;
	uint32_t setStorageCalls;
	uint32_t callsWhileConnected;
	uint32_t disconnects;
	uint32_t lastDisconnectReason;
	size_t internalFree;
	size_t internalLargest;
	size_t internalMinFree;
	size_t psramFree;
	int64_t uptimeS;
	int64_t firstIpS;		// Uptime of the first IP address, -1: none yet
	char apModesBuf[12];
	char psGetResultBuf[DIAG_ERR_NAME_LEN];
	char bandwidthGetResultBuf[DIAG_ERR_NAME_LEN];
};


static void wifi_collect_diag(struct WlanDiag &d)
{
	memset(&d, 0, sizeof(d));
	d.connected = WIFIConnected;
	d.rssi = -127;
	d.phyMode = "unknown";
	d.apModes = "";
	d.bandwidthConfigured = "unknown";
	d.bandwidthConfiguredRaw = -1;
	d.bandwidthGetResult = "not initialized";
	d.bandwidthInUse = "unknown";
	d.ps = "unknown";
	d.psGetResult = "not initialized";
	d.psGetErr = -1;
	d.apSecondChannel = "unknown";
	d.channelSecond = "unknown";
	d.apPhy11b = -1;
	d.apPhy11g = -1;
	d.apPhy11n = -1;
	d.listenInterval = -1;
	d.countrySchan = -1;
	d.countryNchan = -1;
	d.pmConfigured = -1;
	d.pmMaxFreqMhz = -1;
	d.pmMinFreqMhz = -1;
	d.pmLightSleep = -1;
	d.pmfCapable = -1;
	d.pmfRequired = -1;

	if (wifiInitDone) {
		auto ap = std::make_unique<wifi_ap_record_t>();
		if (esp_wifi_sta_get_ap_info(ap.get()) == ESP_OK) {
			d.rssi = ap->rssi;
			d.channel = ap->primary;
			d.apSecondChannel = wifi_second_chan_name(ap->second);
			d.apPhy11b = ap->phy_11b ? 1 : 0;
			d.apPhy11g = ap->phy_11g ? 1 : 0;
			d.apPhy11n = ap->phy_11n ? 1 : 0;
			snprintf(d.apModesBuf, sizeof(d.apModesBuf), "%s%s%s", ap->phy_11b ? "b" : "", ap->phy_11g ? "g" : "", ap->phy_11n ? "n" : "");
			d.apModes = d.apModesBuf;
			wifi_phy_mode_t phy;
			if (esp_wifi_sta_get_negotiated_phymode(&phy) == ESP_OK) {
				d.phyMode = wifi_phy_mode_name(phy);
				d.bandwidthInUse = wifi_phy_width_name(phy);
			}
		}
		{
			uint8_t primary = 0;
			wifi_second_chan_t second;
			if (esp_wifi_get_channel(&primary, &second) == ESP_OK) {
				if (d.channel == 0)
					d.channel = primary;
				d.channelSecond = wifi_second_chan_name(second);
			}
		}

		uint8_t protocols = 0;
		if (esp_wifi_get_protocol(WIFI_IF_STA, &protocols) == ESP_OK)
			d.protocols = protocols;

		wifi_bandwidth_t bw;
		esp_err_t bwErr = esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
		d.bandwidthGetResult = diag_err_name(bwErr, d.bandwidthGetResultBuf);
		if (bwErr == ESP_OK) {
			d.bandwidthConfigured = wifi_bandwidth_name(bw);
			d.bandwidthConfiguredRaw = (int)bw;
		}

		/* Was "UNKNOWN ERROR" even for ESP_OK: CONFIG_ESP_ERR_TO_NAME_LOOKUP=n leaves esp_err_to_name() without names */
		wifi_ps_type_t ps;
		esp_err_t psErr = esp_wifi_get_ps(&ps);
		d.psGetErr = (int)psErr;
		d.psGetResult = diag_err_name(psErr, d.psGetResultBuf);
		if (psErr == ESP_OK)
			d.ps = wifi_ps_name(ps);

		wifi_country_t country;
		memset(&country, 0, sizeof(country));
		if (esp_wifi_get_country(&country) == ESP_OK) {
			size_t n = 0;
			for (size_t i = 0; (i < sizeof(country.cc)) && (country.cc[i] != '\0'); ++i) {
				char c = country.cc[i];		// Third character: ' ', 'O', 'I' or a table number: keep letters and digits only
				d.countryCode[n++] = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? c : '_';
			}
			while ((n > 0) && (d.countryCode[n - 1] == '_'))
				--n;
			d.countryCode[n] = '\0';
			d.countrySchan = country.schan;
			d.countryNchan = country.nchan;
		}

		auto conf = std::make_unique<wifi_config_t>();	// Read only for listen interval and PMF; wiped (holds the password)
		if (esp_wifi_get_config(WIFI_IF_STA, conf.get()) == ESP_OK) {
			d.listenInterval = conf->sta.listen_interval;
			d.pmfCapable = conf->sta.pmf_cfg.capable ? 1 : 0;
			d.pmfRequired = conf->sta.pmf_cfg.required ? 1 : 0;
		}
		mbedtls_platform_zeroize(conf.get(), sizeof(*conf));
	}

#if CONFIG_PM_ENABLE
	esp_pm_config_t pm;
	memset(&pm, 0, sizeof(pm));
	if (esp_pm_get_configuration(&pm) == ESP_OK) {
		d.pmConfigured = 1;
		d.pmMaxFreqMhz = pm.max_freq_mhz;
		d.pmMinFreqMhz = pm.min_freq_mhz;
		d.pmLightSleep = pm.light_sleep_enable ? 1 : 0;
	}
	else {
		d.pmConfigured = 0;
	}
#endif

	d.setConfigCalls = wifiSetConfigCalls;
	d.setStorageCalls = wifiSetStorageCalls;
	d.callsWhileConnected = wifiDriverCallsConnected;
	d.disconnects = wifiDisconnectEvents;
	d.lastDisconnectReason = wifiLastDisconnectReason;
	d.internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
	d.internalLargest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
	d.internalMinFree = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
	d.psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
	int64_t now = esp_timer_get_time();
	d.uptimeS = now / 1000000;
	int64_t firstIp = wifiFirstIpUs;
	d.firstIpS = (firstIp != 0) ? (firstIp / 1000000) : -1;
}


std::string WlanDiagJson(void)
{
	auto dHeap = std::make_unique<struct WlanDiag>();
	struct WlanDiag &d = *dHeap;
	wifi_collect_diag(d);

	/* No %lld / %llu: the ROM printf (CONFIG_NEWLIB_NANO_FORMAT) printed "ld" for them (invalid JSON); fmt_int64.h */
	char uptimeStr[FMT_INT64_LEN];
	char firstIpStr[FMT_INT64_LEN];
	char buf[1408];
	snprintf(buf, sizeof(buf),
			 "{\"connected\":%s,\"rssi\":%d,\"channel\":%d,\"ap_second_channel\":\"%s\",\"channel_second\":\"%s\","
			 "\"phy_mode\":\"%s\",\"ap_phy\":\"%s\","
			 "\"ap_phy_11b\":%d,\"ap_phy_11g\":%d,\"ap_phy_11n\":%d,\"protocols\":%u,"
			 "\"bandwidth_in_use\":\"%s\",\"bandwidth_configured\":\"%s\",\"bandwidth_configured_raw\":%d,"
			 "\"bandwidth_get_result\":\"%s\","
			 "\"power_save\":\"%s\",\"power_save_get_result\":\"%s\",\"power_save_get_err\":%d,\"listen_interval\":%d,"
			 "\"pmf_capable\":%d,\"pmf_required\":%d,"
			 "\"country\":{\"cc\":\"%s\",\"schan\":%d,\"nchan\":%d},"
			 "\"pm\":{\"configured\":%d,\"max_freq_mhz\":%d,\"min_freq_mhz\":%d,\"light_sleep_enable\":%d},"
			 "\"set_config_calls\":%lu,\"set_storage_calls\":%lu,\"driver_calls_while_connected\":%lu,"
			 "\"disconnects\":%lu,\"last_disconnect_reason\":%lu,"
			 "\"heap_internal_free\":%u,\"heap_internal_largest\":%u,\"heap_internal_min_free\":%u,\"psram_free\":%u,"
			 "\"uptime_s\":%s,\"first_ip_uptime_s\":%s}",
			 d.connected ? "true" : "false", d.rssi, d.channel, d.apSecondChannel, d.channelSecond, d.phyMode, d.apModes,
			 d.apPhy11b, d.apPhy11g, d.apPhy11n, (unsigned)d.protocols,
			 d.bandwidthInUse, d.bandwidthConfigured, d.bandwidthConfiguredRaw, d.bandwidthGetResult,
			 d.ps, d.psGetResult, d.psGetErr, d.listenInterval, d.pmfCapable, d.pmfRequired,
			 d.countryCode, d.countrySchan, d.countryNchan,
			 d.pmConfigured, d.pmMaxFreqMhz, d.pmMinFreqMhz, d.pmLightSleep,
			 (unsigned long)d.setConfigCalls, (unsigned long)d.setStorageCalls, (unsigned long)d.callsWhileConnected,
			 (unsigned long)d.disconnects, (unsigned long)d.lastDisconnectReason,
			 (unsigned)d.internalFree, (unsigned)d.internalLargest, (unsigned)d.internalMinFree, (unsigned)d.psramFree,
			 fmt_i64(uptimeStr, d.uptimeS), fmt_i64(firstIpStr, d.firstIpS));
	return std::string(buf);
}


/* Bench diagnostics (GET /api/v1/diag?mdns=off): stop the mDNS responder until reboot (a later hostname change does
 * not start it again). Returns whether it was running. */
bool WlanDiagMdnsOff(void)
{
	bool wasRunning = mdnsStarted;
	mdnsDiagOff = true;
	if (mdnsStarted) {
		mdns_free();
		mdnsStarted = false;
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "mDNS stopped via /api/v1/diag, until reboot");
	}
	return wasRunning;
}


bool WlanMdnsRunning(void)
{
	return mdnsStarted;
}


/* Station power save mode for A/B tests without a rebuild (GET /api/v1/wifi?ps=none|min|max). Not persisted: the next
 * boot uses the default again (WIFI_PS_MIN_MODEM). ESP_ERR_INVALID_ARG: unknown mode (nothing changed),
 * ESP_ERR_INVALID_STATE: the WiFi driver is not initialized. */
esp_err_t WlanSetPowerSave(const std::string &mode)
{
	wifi_ps_type_t ps;
	if (mode == "none")
		ps = WIFI_PS_NONE;
	else if (mode == "min")
		ps = WIFI_PS_MIN_MODEM;
	else if (mode == "max")
		ps = WIFI_PS_MAX_MODEM;
	else
		return ESP_ERR_INVALID_ARG;

	if (!wifiInitDone)
		return ESP_ERR_INVALID_STATE;

	wifi_ps_type_t before;
	const char *beforeName = (esp_wifi_get_ps(&before) == ESP_OK) ? wifi_ps_name(before) : "unknown";
	esp_err_t err = esp_wifi_set_ps(ps);
	if (err == ESP_OK)
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, std::string("WiFi power save set to ") + wifi_ps_name(ps) + " (was " +
							beforeName + ") via /api/v1/wifi, until reboot");
	else
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("WiFi power save ") + wifi_ps_name(ps) + " failed: " +
							esp_err_to_name(err));
	return err;
}


#define WLAN_DIAG_LOG_DELAY_MS	60000

/* Once: 60 s after the first IP address, one INFO line with the numbers of /api/v1/wifi */
static void task_wlan_diag(void *pvParameter)
{
	xEventGroupWaitBits(wifiEventGroup, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
	int64_t firstIp = wifiFirstIpUs;
	int64_t dueUs = ((firstIp != 0) ? firstIp : esp_timer_get_time()) + (int64_t)WLAN_DIAG_LOG_DELAY_MS * 1000;
	int64_t waitUs = dueUs - esp_timer_get_time();
	if (waitUs > 0)
		vTaskDelay(pdMS_TO_TICKS(waitUs / 1000) + 1);

	{
		auto dHeap = std::make_unique<struct WlanDiag>();
		struct WlanDiag &d = *dHeap;
		wifi_collect_diag(d);
		char uptimeStr[FMT_INT64_LEN];
		char buf[512];
		snprintf(buf, sizeof(buf), "WiFi 60 s after first IP: connected %d, RSSI %d, channel %d, phy %s (AP %s, protocols 0x%x), "
				 "width in use %s (configured %s), "
				 "power save %s, listen interval %d, set_config %lu, set_storage %lu, while connected %lu, disconnects %lu "
				 "(last reason %lu), internal heap free %u largest %u min %u, PSRAM free %u, uptime %s s",
				 d.connected ? 1 : 0, d.rssi, d.channel, d.phyMode, d.apModes, (unsigned)d.protocols, d.bandwidthInUse,
				 d.bandwidthConfigured,
				 d.ps, d.listenInterval, (unsigned long)d.setConfigCalls, (unsigned long)d.setStorageCalls,
				 (unsigned long)d.callsWhileConnected, (unsigned long)d.disconnects, (unsigned long)d.lastDisconnectReason,
				 (unsigned)d.internalFree, (unsigned)d.internalLargest, (unsigned)d.internalMinFree, (unsigned)d.psramFree,
				 fmt_i64(uptimeStr, d.uptimeS));
		LogFile.WriteToFile(ESP_LOG_INFO, TAG, std::string(buf));
	}

	wlan_log_task_stack("wlan_diag");
	vTaskDelete(NULL);
}


/* True if the WiFi driver has STA settings stored (NVS). Before wifi_init_sta() it initializes and deinitializes
 * the WiFi driver (result cached), so call it only before wifi_init_sta() / wifi_init_softAP(); after wifi_init_sta()
 * it returns what wifi_init_sta() read. Needs NVS (nvs_flash_init) to be initialized.
 * Leaves esp_netif and the default event loop initialized (both init functions accept that). */
bool WlanDriverStaConfigStored(void)
{
	if (wifiInitDone)	// The driver is running: never deinit it here
		return !driverStoredSSID.empty();

	if (driverStaConfigStoredCache >= 0)
		return (driverStaConfigStoredCache == 1);

	if (esp_netif_init() != ESP_OK)
		return false;

	esp_err_t retval = esp_event_loop_create_default();	// The supplicant registers event handlers during esp_wifi_init
	if (retval != ESP_OK && retval != ESP_ERR_INVALID_STATE)
		return false;

	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
	if (esp_wifi_init(&cfg) != ESP_OK)
		return false;

	auto stored = std::make_unique<wifi_config_t>();	// Zeroed. Heap: runs on the main task (CheckStartAPMode)
	wifiSetStorageCalls++;	// RAM for the probe (driver not started: never while connected)
	bool isStored = (esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK) &&	// The probe must not write the mode to NVS
					(esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) &&
					(esp_wifi_get_config(WIFI_IF_STA, stored.get()) == ESP_OK) &&
					(stored->sta.ssid[0] != '\0');

	mbedtls_platform_zeroize(stored.get(), sizeof(*stored));	// Holds the driver's stored WiFi password
	wifiSetStorageCalls++;
	esp_wifi_set_storage(WIFI_STORAGE_FLASH);	// Default again: wifi_init_sta() must load (and store) the settings in NVS
	esp_wifi_deinit();
	driverStaConfigStoredCache = isStored ? 1 : 0;
	return isStored;
}


esp_err_t wifi_init_sta(void)
{
	esp_err_t retval = esp_netif_init();
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_netif_init: Error: "  + std::to_string(retval));
		return retval;
	}

    retval = esp_event_loop_create_default();
	if (retval != ESP_OK && retval != ESP_ERR_INVALID_STATE) {	// May already exist, see WlanDriverStaConfigStored
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_event_loop_create_default: Error: "  + std::to_string(retval));
		return retval;
	}

	wifiEventGroup = xEventGroupCreate();
	if (wifiEventGroup == NULL) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "xEventGroupCreate: Out of memory");
		return ESP_ERR_NO_MEM;
	}
	
    my_sta = esp_netif_create_default_wifi_sta();

	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    retval = esp_wifi_init(&cfg);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_init: Error: "  + std::to_string(retval));
		return retval;
	}
	wifiInitDone = true;

	/* Same order as stock v16.1.0: handlers registered, then set_mode, set_config, esp_wifi_start (no events before it) */
    retval = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &event_handler, NULL, NULL);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_event_handler_instance_register - WIFI_ANY: Error: "  + std::to_string(retval));
		return retval;
	}

    retval = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &event_handler, NULL, NULL);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_event_handler_instance_register - GOT_IP: Error: "  + std::to_string(retval));
		return retval;
	}

	#ifdef WLAN_USE_MESH_ROAMING
	retval = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_BSS_RSSI_LOW,
                                                        &esp_bss_rssi_low_handler, NULL, NULL);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_event_handler_instance_register - BSS_RSSI_LOW: Error: "  + std::to_string(retval));
		return retval;
	}
	#endif

    retval = esp_wifi_set_mode(WIFI_MODE_STA);
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_set_mode: Error: "  + std::to_string(retval));
		return retval;
	}

	/* STA settings the WiFi driver restored from NVS (default WIFI_STORAGE_FLASH), read before esp_wifi_set_config overwrites them */
	{
		auto stored = std::make_unique<wifi_config_t>();	// Zeroed. Heap: wifi_init_sta runs on the main task
		if (esp_wifi_get_config(WIFI_IF_STA, stored.get()) == ESP_OK) {
			driverStoredSSID = std::string((const char*)stored->sta.ssid, strnlen((const char*)stored->sta.ssid, sizeof(stored->sta.ssid)));
			driverStoredPassword = std::string((const char*)stored->sta.password, strnlen((const char*)stored->sta.password, sizeof(stored->sta.password)));
		}
		mbedtls_platform_zeroize(stored.get(), sizeof(*stored));	// Holds the driver's stored WiFi password
	}

	if (wlanConfigSource == WLAN_CONFIG_SOURCE_NONE) {	// No usable wlan.ini
		if (driverStoredSSID.empty()) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "No WiFi settings: no usable wlan.ini and none stored by the WiFi driver. Device init aborted!");
			return ESP_ERR_NOT_FOUND;
		}
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No usable wlan.ini, using the WiFi settings stored by the WiFi driver, SSID: " + driverStoredSSID);
		bool noAuth;
		{	// wlan_config keeps what LoadWlanConfig() parsed from a wlan.ini with an unusable SSID (HTTP credentials, hostname, IP)
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			wlan_config.ssid = driverStoredSSID;
			wlan_config.password = driverStoredPassword;
			noAuth = wlan_config.http_username.empty() || wlan_config.http_password.empty();
		}
		wlanConfigSource = WLAN_CONFIG_SOURCE_DRIVER;
		if (noAuth) {
			if ((WlanFlashCopyAvailable() && FileExists(WLAN_CONFIG_FILE)) || (WlanCardCopyAccessible() && FileExists(WLAN_CONFIG_FILE_CARD)))
				LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "wlan.ini not usable and without HTTP credentials: web interface and API run without authentication");
			else
				LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No wlan.ini: no HTTP credentials, web interface and API run without authentication");
		}
	}

	/* Give the settings to the WiFi driver. If it refuses them (e.g. ESP_ERR_WIFI_PASSWORD) or the IP settings fail, fall back
	 * (SD card -> flash copy -> settings stored by the WiFi driver) instead of stopping the boot */
	auto activeHeap = std::make_unique<struct wlan_config>();	// Heap: wifi_init_sta runs on the main task
	struct wlan_config &active = *activeHeap;
	bool reconfigure = false;
	for (;;) {
		WlanConfigSource source = wlanConfigSource;
		{
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			active = wlan_config;
		}

		retval = wifi_apply_storage(source);
		if (retval != ESP_OK && source == WLAN_CONFIG_SOURCE_CARD) {
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from SD card get stored by the WiFi driver before they are proven");
		}

		retval = wifi_apply_sta_config(active);
		if (retval == ESP_OK)
			retval = wifi_apply_ip_config(active, reconfigure);
		if (retval == ESP_OK)
			break;

		auto fallbackHeap = std::make_unique<struct wlan_config>();
		struct wlan_config &fallback = *fallbackHeap;
		WlanConfigSource fallbackSource;
		if (wifi_get_fallback(source, active, false, fallback, fallbackSource)) {
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from " + wifi_source_name(source) + " not usable (error " +
													std::to_string(retval) + "), falling back to the ones from " + wifi_source_name(fallbackSource));
		}
		else if (!active.ipaddress.empty() && !active.gateway.empty() && !active.netmask.empty()) {	// Last try: same settings with DHCP
			fallback = active;
			fallback.ipaddress = "";
			fallback.gateway = "";
			fallback.netmask = "";
			fallback.dns = "";
			fallbackSource = source;
			LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings from " + wifi_source_name(source) + " not usable (error " +
													std::to_string(retval) + "), trying them with DHCP instead of the static IP");
		}
		else {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings from " + wifi_source_name(source) + " not usable (error " +
													std::to_string(retval) + ") and no other WiFi settings available");
			return retval;
		}
		{
			std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
			wlan_config = fallback;
		}
		wlanConfigSource = fallbackSource;
		reconfigure = true;	// The failed settings may have stopped DHCP
	}

	retval = esp_wifi_start();
	if (retval != ESP_OK) {
		LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_wifi_start: Error: "  + std::to_string(retval));
		return retval;
	}

    wifi_apply_hostname(active.hostname);

	if (wlanConfigSource == WLAN_CONFIG_SOURCE_CARD) {	// Import into flash after a successful connection, else fall back
		if (xTaskCreate(&task_wlan_card_import, "wlan_card_import", WLAN_TASK_STACK_SIZE, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to create task for WiFi settings import from SD card");
		}
	}

	if (xTaskCreate(&task_wlan_diag, "wlan_diag", WLAN_TASK_STACK_SIZE, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
		LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Failed to create task for the WiFi diagnostics log line");
	}

	if (wlanFlashCopyUnconfirmed) {	// Confirm them with the first IP address, else setup access point after the time limit
		if (xTaskCreate(&task_wlan_unconfirmed, "wlan_unconfirmed", WLAN_TASK_STACK_SIZE, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to create task for unconfirmed WiFi settings");
		}
	}

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Init successful");
	return ESP_OK;
}


int get_WIFI_RSSI()
{
	wifi_ap_record_t ap;
	if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) 
		return ap.rssi;
	else
		return -127;	// Return -127 if no info available e.g. not connected
}


/*std::string getIp() {
	esp_netif_ip_info_t ip_info;
	ESP_ERROR_CHECK(esp_netif_get_ip_info(my_sta, ip_info));
	char ipFormated[4*3+3+1];
    sprintf(ipFormated, IPSTR, IP2STR(&ip_info.ip));
	return std::string(ipFormated);
}*/


bool getWIFIisConnected() 
{
    return WIFIConnected;
}


void WIFIDestroy() 
{	
	esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler);
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler);
	#ifdef WLAN_USE_MESH_ROAMING
	esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_BSS_RSSI_LOW, esp_bss_rssi_low_handler);
	#endif

	esp_wifi_disconnect();
	esp_wifi_stop();
	esp_wifi_deinit();
}

