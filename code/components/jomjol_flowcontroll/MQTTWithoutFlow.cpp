#ifdef ENABLE_MQTT

/* MQTT when the flow does not run (fork addition)
 * ==============================================
 * Normally ClassFlowMQTT (inside the flow) owns the MQTT client: it reads [MQTT] from config.ini and starts the
 * client from doInit(). When app_main skips the flow because of a critical error (e.g. no SD card), nothing
 * would start MQTT and Home Assistant would only see the device as gone.
 *
 * MQTTStartWithoutFlow() is called from app_main only when the flow task is NOT started. It reads config.ini with
 * the unchanged ClassFlowMQTT::ReadParameter() (same keys and parsing rules), configures and starts the client with
 * ClassFlowMQTT::Start(), and then publishes the device state on the existing topics:
 *  - <maintopic>/connection (LWT "connected"), uptime, freeMem, wifiRSSI, CPUtemp (publishSystemData)
 *  - Home Assistant discovery (system entities only) and static topics (sendDiscovery_and_static_Topics)
 *  - <maintopic>/status: why the flow does not run, e.g. "SD card missing"
 *  - <maintopic>[/<number>]/error: "Flow not running: ..." so the Home Assistant "Problem" sensors turn on
 * These are published on connect and then every MQTT_NO_FLOW_REPUBLISH_INTERVAL_MS.
 */

#include <string>
#include <vector>
#include <algorithm>
#include <type_traits>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "MainFlowControl.h"
#include "ClassFlowMQTT.h"
#include "ClassFlowPostProcessing.h"
#include "interface_mqtt.h"
#include "server_mqtt.h"
#include "ClassLogFile.h"
#include "connect_wlan.h"
#include "Helper.h"
#include "../../include/defines.h"

static const char *TAG = "MQTT NOFLOW";

#define MQTT_NO_FLOW_REPUBLISH_INTERVAL_MS  (5 * 60 * 1000)
#define MQTT_NO_FLOW_TASK_STACK_SIZE        (8 * 1024)      // The 16 KB flow task is not created in this mode


/* TODO(fork): SYSTEM_STATUS_SDCARD_MISSING is added to SystemStatusFlag_t (Helper.h) by the no-card boot branch.
 * Until that branch is merged it does not exist here, so detect it at compile time: value is the flag if the
 * enumerator exists, else 0 (not described). Once merged, this can be replaced by SYSTEM_STATUS_SDCARD_MISSING. */
template <typename E, typename = void>
struct SDCardMissingFlag {
    static constexpr int value = 0;
};

template <typename E>
struct SDCardMissingFlag<E, std::void_t<decltype(E::SYSTEM_STATUS_SDCARD_MISSING)>> {
    static constexpr int value = (int)E::SYSTEM_STATUS_SDCARD_MISSING;
};


/* ClassFlowMQTT with access to what the flow keeps protected, plus a reader for the parts of config.ini needed
 * without the flow. The [MQTT] section itself is parsed by the unchanged ClassFlowMQTT::ReadParameter(). */
class ClassFlowMQTTNoFlow : public ClassFlowMQTT
{
public:
    ClassFlowMQTTNoFlow(std::vector<ClassFlow*>* lfc) : ClassFlowMQTT(lfc) {}

    bool getRetainFlag(void) { return SetRetainFlag; }

    /* Returns true if an enabled [MQTT] section was found.
     * _interval: [AutoTimer] Interval (minutes), parsed like ClassFlowControll::ReadParameter()
     * _numberNames: number names from the ROIs of enabled [Digits]/[Analog] sections, as ClassFlowCNNGeneral names them */
    bool ReadConfig(FILE* pFile, float &_interval, std::vector<std::string> &_numberNames)
    {
        bool mqttFound = false;
        std::string line;
        bool haveLine = getNextLine(pFile, &line);

        while (haveLine) {
            if (!isNewParagraph(line)) {
                haveLine = getNextLine(pFile, &line);
                continue;
            }

            std::string section = toUpper(line);   // A disabled section (";[...]") matches none of the names below

            if (section == "[MQTT]") {
                mqttFound = ReadParameter(pFile, line);     // Returns with 'line' holding the next paragraph, or "" at end of file
                haveLine = (line.size() > 0);
                continue;
            }

            bool controlSection = (section == "[AUTOTIMER]") || (section == "[DEBUG]") || (section == "[SYSTEM]") || (section == "[DATALOGGING]");
            bool roiSection = (section == "[ANALOG]") || (section.compare(0, 7, "[DIGITS") == 0);

            while ((haveLine = getNextLine(pFile, &line)) && !isNewParagraph(line)) {
                if (controlSection) {
                    std::vector<std::string> splitted = ZerlegeZeile(line, " =");
                    if ((splitted.size() > 1) && (toUpper(splitted[0]) == "INTERVAL") && isStringNumeric(splitted[1])) {
                        _interval = std::stof(splitted[1]);
                    }
                }
                else if (roiSection) {
                    std::vector<std::string> splitted = ZerlegeZeile(line);
                    if (splitted.size() >= 5) { // ROI line: <number>.<roi> x y dx dy [ccw]
                        size_t pos = splitted[0].find_first_of(".");
                        std::string name = (pos != std::string::npos) ? splitted[0].substr(0, pos) : "default";
                        if (std::find(_numberNames.begin(), _numberNames.end(), name) == _numberNames.end()) {
                            _numberNames.push_back(name);
                        }
                    }
                }
            }
        }

        return mqttFound;
    }
};


static std::vector<ClassFlow*> noFlowEmptyList;         // Flow list for the dummy post-processing (no other flow steps)
static std::vector<ClassFlow*> noFlowList;              // Flow list for ClassFlowMQTT: only the dummy post-processing
static ClassFlowPostProcessing *noFlowPostProcessing = NULL;
static ClassFlowMQTTNoFlow *noFlowMQTT = NULL;
static std::vector<std::string> noFlowNumberNames;
static TaskHandle_t xHandleTaskMQTTNoFlow = NULL;


/* Human readable list of the set system status flags, e.g. "SD card missing" */
static std::string describeSystemStatus(void)
{
    struct {
        int flag;
        const char *text;
    } const knownFlags[] = {
        { SDCardMissingFlag<SystemStatusFlag_t>::value, "SD card missing" },
        { SYSTEM_STATUS_PSRAM_BAD,                      "PSRAM bad" },
        { SYSTEM_STATUS_HEAP_TOO_SMALL,                 "Heap too small" },
        { SYSTEM_STATUS_CAM_BAD,                        "Camera bad" },
        { SYSTEM_STATUS_SDCARD_CHECK_BAD,               "SD card check failed" },
        { SYSTEM_STATUS_FOLDER_CHECK_BAD,               "SD card folder/file check failed" },
        { SYSTEM_STATUS_CAM_FB_BAD,                     "Camera framebuffer bad" },
        { SYSTEM_STATUS_NTP_BAD,                        "Time sync failed" },
    };

    int status = getSystemStatus();
    int described = 0;
    std::string text = "";

    for (const auto &known : knownFlags) {
        if ((known.flag != 0) && ((status & known.flag) == known.flag) && ((described & known.flag) == 0)) {
            text += (text.empty() ? "" : ", ") + std::string(known.text);
            described |= known.flag;
        }
    }

    if (status & ~described) {
        char buf[20];
        snprintf(buf, sizeof(buf), "0x%08X", (unsigned int)(status & ~described));
        text += (text.empty() ? "" : ", ") + std::string("Error ") + buf;
    }

    if (text.empty()) {
        text = "Flow not started";
    }

    return text;
}


static void publishNoFlowState(void)
{
    if (!getMQTTisConnected()) {
        MQTT_Init();    // Starts the client if an earlier start failed; returns at once if it is running (connecting)
        return;
    }

    MQTTresetPublishFailure();      // There are no flow rounds in this mode: allow a retry after a failed cycle

    sendDiscovery_and_static_Topics();  // Only sends if scheduled (first connect, or /mqtt_publish_discovery)
    publishSystemData(1);               // Includes the LWT "connected" message

    std::string maintopic = mqttServer_getMainTopic();
    std::string status = describeSystemStatus();

    MQTTPublish(maintopic + "/" + "status", status, 1, false);  // Same retain setting as ClassFlowControll uses for status

    /* Same error topics as ClassFlowMQTT::doFlow(), so the Home Assistant "Problem" sensors show the problem */
    for (const auto &name : noFlowNumberNames) {
        std::string topic = (name == "default") ? (maintopic + "/error") : (maintopic + "/" + name + "/error");
        MQTTPublish(topic, "Flow not running: " + status, 1, noFlowMQTT->getRetainFlag());
    }
}


static void task_MQTTNoFlow(void *pvParameter)
{
    while (true) {
        /* Woken by the connect callback, else republish periodically */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(MQTT_NO_FLOW_REPUBLISH_INTERVAL_MS));
        publishNoFlowState();
    }
}


void MQTTStartWithoutFlow(void)
{
    if (noFlowMQTT != NULL) {   // Only once
        return;
    }

    if (getSystemStatus() == 0) {   // Defensive: without any error flag the flow runs and owns MQTT
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No system error, MQTT is left to the flow");
        return;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Flow not started (" + describeSystemStatus() + "), starting MQTT without flow");

    FILE* pFile = fopen(FormatFileName(CONFIG_FILE).c_str(), "r");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Config file not readable (" + std::string(CONFIG_FILE) + "), MQTT not started");
        return;
    }

    /* ClassFlowMQTT expects a post-processing step (number list, Domoticz IDX). Give it one without numbers */
    noFlowPostProcessing = new ClassFlowPostProcessing(&noFlowEmptyList, NULL, NULL);
    noFlowList.push_back(noFlowPostProcessing);
    noFlowMQTT = new ClassFlowMQTTNoFlow(&noFlowList);

    float interval = 10; // Minutes, same default as ClassFlowControll
    bool mqttFound = noFlowMQTT->ReadConfig(pFile, interval, noFlowNumberNames);
    fclose(pFile);

    if (!mqttFound) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "MQTT not enabled in config, not started");
        return;
    }

    BaseType_t xReturned = xTaskCreate(&task_MQTTNoFlow, "task_MQTTNoFlow", MQTT_NO_FLOW_TASK_STACK_SIZE, NULL,
                                       tskIDLE_PRIORITY + 1, &xHandleTaskMQTTNoFlow);
    if (xReturned != pdPASS) {
        xHandleTaskMQTTNoFlow = NULL;
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Creation of task_MQTTNoFlow failed, state will not be published");
    }

    MQTTregisterConnectFunction("noflow_state", []() {
        if (xHandleTaskMQTTNoFlow != NULL) {
            xTaskNotifyGive(xHandleTaskMQTTNoFlow);
        }
    });

    /* Same start as the flow: MQTT_Configure() + MQTT_Init(). If WiFi is not up yet, the WiFi "got IP" event
     * starts the client (MQTT_Init() in connect_wlan.cpp, only once getMQTTisEnabled()) */
    if (noFlowMQTT->Start(interval)) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "MQTT client started without flow");
    }
    else if (getMQTTisEnabled() && !getWIFIisConnected()) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "MQTT configured without flow, client starts once WiFi is connected");
    }
    else if (getMQTTisEnabled()) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "MQTT client start failed, retrying every few minutes");
    }
    else { // MQTT_Configure() failed and logged why: nothing to publish
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "MQTT configuration failed, not started");
        MQTTunregisterConnectFunction("noflow_state");
        if (xHandleTaskMQTTNoFlow != NULL) {
            vTaskDelete(xHandleTaskMQTTNoFlow);
            xHandleTaskMQTTNoFlow = NULL;
        }
    }
}

#endif //ENABLE_MQTT
