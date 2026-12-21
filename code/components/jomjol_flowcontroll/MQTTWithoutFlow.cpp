#ifdef ENABLE_MQTT

/* MQTT when the flow does not run (fork addition)
 * ==============================================
 * Normally ClassFlowMQTT (inside the flow) owns the MQTT client: it reads [MQTT] from config.ini and starts the
 * client from doInit(). When app_main skips the flow because of a critical error (e.g. no SD card), nothing
 * would start MQTT and Home Assistant would only see the device as gone.
 *
 * MQTTStartWithoutFlow() is called from app_main only when the flow task is NOT started. It only creates
 * task_MQTTNoFlow (app_main's stack is small); the task reads config.ini with the unchanged
 * ClassFlowMQTT::ReadParameter() (same keys and parsing rules), configures and starts the client with
 * ClassFlowMQTT::Start(), and then publishes the device state on the existing topics:
 *  - <maintopic>/connection (LWT "connected"), uptime, freeMem, wifiRSSI, CPUtemp (publishSystemData)
 *  - Home Assistant discovery (system entities plus the per-number entities, so the "Problem" sensors exist)
 *    and static topics (sendDiscovery_and_static_Topics)
 *  - <maintopic>/status: why the flow does not run, e.g. "SD card missing"
 *  - <maintopic>[/<number>]/error: "Flow not running: ..." so the Home Assistant "Problem" sensors turn on
 * These are published on connect, after GET /mqtt_publish_discovery and then every MQTT_NO_FLOW_REPUBLISH_INTERVAL_MS.
 * <maintopic>/interval is not published (no rounds run; the retained value of the flow stays).
 *
 * config.ini (CONFIG_FILE, /sdcard/config/config.ini) and the MQTT certificate files (/sdcard/config/certs) are in
 * the LittleFS "settings" partition in flash, mounted at /sdcard/config (STORAGE_DESIGN.md), so this works with no
 * SD card. Without a config.ini in flash MQTT is not started.
 */

#include <string>
#include <vector>
#include <algorithm>
#include <utility>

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


/* ClassFlowMQTT with access to what the flow keeps protected, plus a reader for the parts of config.ini needed
 * without the flow. The [MQTT] section itself is parsed by the unchanged ClassFlowMQTT::ReadParameter(). */
class ClassFlowMQTTNoFlow : public ClassFlowMQTT
{
public:
    ClassFlowMQTTNoFlow(std::vector<ClassFlow*>* lfc) : ClassFlowMQTT(lfc) {}

    bool getRetainFlag(void) { return SetRetainFlag; }

    /* Returns true if an enabled [MQTT] section was found.
     * _interval: [AutoTimer] Interval (minutes), parsed like ClassFlowControll::ReadParameter()
     * _numberNames: number names from the ROIs of enabled [Digits]/[Analog] sections, as ClassFlowCNNGeneral names
     *               them, digits first like ClassFlowPostProcessing::InitNUMBERS()
     * _allowNegativeRates: the [PostProcessing] AllowNegativeRates lines in file order, as (key, value), where key is
     *               "<number>.AllowNegativeRates" or "AllowNegativeRates" (all numbers); see applyAllowNegativeRates() */
    bool ReadConfig(FILE* pFile, float &_interval, std::vector<std::string> &_numberNames,
                    std::vector<std::pair<std::string, std::string>> &_allowNegativeRates)
    {
        bool mqttFound = false;
        std::vector<std::string> digitNames, analogNames;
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
            bool postProcessingSection = (section == "[POSTPROCESSING]");
            /* The flow reads ROIs only from these two: ClassFlowControll::CreateClassFlow() creates a CNN step for
             * [Analog] and "[Digits..." and ClassFlowCNNGeneral::ReadParameter() then accepts only [Analog], [Digit]
             * and [Digits], so a legacy [Digit] section gets no flow step and its numbers never exist in the flow. */
            std::vector<std::string> *roiNames = (section == "[ANALOG]") ? &analogNames : ((section == "[DIGITS]") ? &digitNames : NULL);

            while ((haveLine = getNextLine(pFile, &line)) && !isNewParagraph(line)) {
                if (controlSection) {
                    std::vector<std::string> splitted = ZerlegeZeile(line, " =");
                    if ((splitted.size() > 1) && (toUpper(splitted[0]) == "INTERVAL") && isStringNumeric(splitted[1])) {
                        _interval = std::stof(splitted[1]);
                    }
                }
                else if (postProcessingSection) {
                    // Same test as ClassFlowPostProcessing::ReadParameter(): the name after an optional "<number>."
                    std::vector<std::string> splitted = ZerlegeZeile(line);
                    if ((splitted.size() > 1) && (toUpper(GetParameterName(splitted[0])) == "ALLOWNEGATIVERATES")) {
                        _allowNegativeRates.push_back(std::make_pair(splitted[0], splitted[1]));
                    }
                }
                else if (roiNames != NULL) {
                    std::vector<std::string> splitted = ZerlegeZeile(line);
                    if (splitted.size() >= 5) { // ROI line: <number>.<roi> x y dx dy [ccw]
                        size_t pos = splitted[0].find_first_of(".");
                        std::string name = (pos != std::string::npos) ? splitted[0].substr(0, pos) : "default";
                        if (std::find(roiNames->begin(), roiNames->end(), name) == roiNames->end()) {
                            roiNames->push_back(name);
                        }
                    }
                }
            }
        }

        for (const auto *names : { &digitNames, &analogNames }) {
            for (const auto &name : *names) {
                if (std::find(_numberNames.begin(), _numberNames.end(), name) == _numberNames.end()) {
                    _numberNames.push_back(name);
                }
            }
        }

        return mqttFound;
    }
};


/* Sets AllowNegativeRates of the placeholder numbers like ClassFlowPostProcessing::handleAllowNegativeRate(), in
 * file order: "AllowNegativeRates" sets all numbers, "<number>.AllowNegativeRates" that number. Home Assistant
 * discovery derives state_class from it (total / total_increasing), so it must match what the flow announces:
 * otherwise each boot without the flow flips the retained discovery config. */
static void applyAllowNegativeRates(std::vector<NumberPost*> &numbers,
                                    const std::vector<std::pair<std::string, std::string>> &allowNegativeRates)
{
    for (const auto &entry : allowNegativeRates) {
        size_t pos = entry.first.find_first_of(".");
        std::string name = (pos != std::string::npos) ? entry.first.substr(0, pos) : "default";
        std::string value = entry.second;
        bool allow = alphanumericToBoolean(value);
        for (NumberPost *number : numbers) {
            if ((name == "default") || (number->name == name)) {
                number->AllowNegativeRates = allow;
            }
        }
    }
}


static std::vector<ClassFlow*> noFlowEmptyList;         // Flow list for the dummy post-processing (no other flow steps)
static std::vector<ClassFlow*> noFlowList;              // Flow list for ClassFlowMQTT: only the dummy post-processing
static ClassFlowPostProcessing *noFlowPostProcessing = NULL;
static ClassFlowMQTTNoFlow *noFlowMQTT = NULL;
static TaskHandle_t xHandleTaskMQTTNoFlow = NULL;      // Set while task_MQTTNoFlow exists (see MQTTNoFlowActive)
static bool noFlowStartRequested = false;


/* Human readable list of the set system status flags, e.g. "SD card missing" */
static std::string describeSystemStatus(void)
{
    struct {
        int flag;
        const char *text;
    } const knownFlags[] = {
        { SYSTEM_STATUS_SDCARD_MISSING,     "SD card missing" },
        { SYSTEM_STATUS_PSRAM_BAD,          "PSRAM bad" },
        { SYSTEM_STATUS_HEAP_TOO_SMALL,     "Heap too small" },
        { SYSTEM_STATUS_CAM_BAD,            "Camera bad" },
        { SYSTEM_STATUS_SDCARD_CHECK_BAD,   "SD card check failed" },
        { SYSTEM_STATUS_FOLDER_CHECK_BAD,   "SD card folder/file check failed" },
        { SYSTEM_STATUS_CAM_FB_BAD,         "Camera framebuffer bad" },
        { SYSTEM_STATUS_NTP_BAD,            "Time sync failed" },
    };

    int status = getSystemStatus();
    int described = 0;
    std::string text = "";

    if (status & SYSTEM_STATUS_SDCARD_MISSING) {
        described |= SYSTEM_STATUS_SDCARD_CHECK_BAD;    // Follows from the missing card: "SD card missing" says it
    }

    for (const auto &known : knownFlags) {
        if (((status & known.flag) == known.flag) && ((described & known.flag) == 0)) {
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


/* Wakes task_MQTTNoFlow to publish now (MQTT connected, or discovery requested). Runs on the MQTT event task or
 * the web server task: only a task notification, nothing that blocks */
static void wakeNoFlowTask(void)
{
    TaskHandle_t task = xHandleTaskMQTTNoFlow;
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}


/* Frees what startMQTTNoFlow() created, when MQTT is not started after all (not enabled, configuration failed) */
static void freeNoFlowObjects(void)
{
    mqttServer_setParameter(NULL, 0, 0); // ClassFlowMQTT::Start() may have handed over the number list: back to the boot state
    if (noFlowPostProcessing != NULL) {
        for (NumberPost *number : noFlowPostProcessing->NUMBERS) {
            delete number;
        }
        noFlowPostProcessing->NUMBERS.clear();
    }
    noFlowList.clear();
    delete noFlowMQTT;
    noFlowMQTT = NULL;
    delete noFlowPostProcessing;
    noFlowPostProcessing = NULL;
}


/* Publishes one state cycle. Returns true if the client was connected (the cycle was attempted) */
static bool publishNoFlowState(void)
{
    if (!getMQTTisConnected()) {
        MQTT_Init();    // Starts the client if an earlier start failed; returns at once if it is running (connecting)
        return false;
    }

    /* There are no flow rounds in this mode, so getCountFlowRounds() never changes: after a failed publish,
     * MQTTPublish() would stay quiet (and return true) forever. Allow a retry in every cycle */
    MQTTresetPublishFailure();

    /* sendDiscovery_and_static_Topics() clears its "scheduled" flag when any topic was sent. A failure that made
     * the rest of the cycle quiet then looks like success, so keep the flag set for the next cycle in that case */
    bool discoveryScheduled = mqttServer_isDiscoveryScheduled();
    sendDiscovery_and_static_Topics();  // Only sends if scheduled (first connect, or /mqtt_publish_discovery)
    if (discoveryScheduled && MQTTpublishFailedSinceReset()) {
        mqttServer_scheduleDiscovery();
    }

    publishSystemData(1);               // Includes the LWT "connected" message

    std::string maintopic = mqttServer_getMainTopic();
    std::string status = describeSystemStatus();

    MQTTPublish(maintopic + "/" + "status", status, 1, false);  // Same retain setting as ClassFlowControll uses for status

    /* Same error topics as ClassFlowMQTT::doFlow(), so the Home Assistant "Problem" sensors show the problem */
    for (const auto *number : noFlowPostProcessing->NUMBERS) {
        std::string topic = (number->name == "default") ? (maintopic + "/error") : (maintopic + "/" + number->name + "/error");
        MQTTPublish(topic, "Flow not running: " + status, 1, noFlowMQTT->getRetainFlag());
    }

    return true;
}


/* Reads config.ini and starts the client. Returns false if MQTT is not used (nothing to publish) */
static bool startMQTTNoFlow(void)
{
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Flow not started (" + describeSystemStatus() + "), starting MQTT without flow");

    FILE* pFile = fopen(FormatFileName(CONFIG_FILE).c_str(), "r");
    if (pFile == NULL) {
        /* config.ini is in the settings partition in flash (see top): missing there (never uploaded) or not mounted */
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Config file not readable (" + std::string(CONFIG_FILE) + "), MQTT not started");
        return false;
    }

    /* ClassFlowMQTT expects a post-processing step (number list, Domoticz IDX). Give it one that only holds
     * placeholder numbers, created below from the ROI names */
    noFlowPostProcessing = new ClassFlowPostProcessing(&noFlowEmptyList, NULL, NULL);
    noFlowList.push_back(noFlowPostProcessing);
    noFlowMQTT = new ClassFlowMQTTNoFlow(&noFlowList);

    float interval = 10; // Minutes, same default as ClassFlowControll
    std::vector<std::string> numberNames;
    std::vector<std::pair<std::string, std::string>> allowNegativeRates;
    bool mqttFound = noFlowMQTT->ReadConfig(pFile, interval, numberNames, allowNegativeRates);
    fclose(pFile);

    if (!mqttFound) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "MQTT not enabled in config, not started");
        freeNoFlowObjects();
        return false;
    }

    /* Placeholder numbers with the flow's names, so Home Assistant discovery announces the same per-number
     * entities (incl. "Problem") with the same names (the group prefix depends on NUMBERS.size() > 1).
     * Discovery reads only name and AllowNegativeRates; value-initialisation zeroes the rest */
    for (const auto &name : numberNames) {
        NumberPost *number = new NumberPost();
        number->name = name;
        number->AllowNegativeRates = false;     // Default of ClassFlowPostProcessing::InitNUMBERS()
        noFlowPostProcessing->NUMBERS.push_back(number);
    }
    applyAllowNegativeRates(noFlowPostProcessing->NUMBERS, allowNegativeRates);

    MQTTregisterConnectFunction("noflow_state", wakeNoFlowTask);
    mqttServer_setDiscoveryScheduledCallback(wakeNoFlowTask);   // GET /mqtt_publish_discovery: publish now, not in 5 min
    mqttServer_setNoFlowMode(true);                             // No rounds: do not publish <maintopic>/interval

    /* Same start as the flow: MQTT_Configure() + MQTT_Init(). If WiFi is not up yet, the WiFi "got IP" event
     * starts the client (MQTT_Init() in connect_wlan.cpp, only once getMQTTisEnabled()).
     * Keep-alive: Start() derives it from the [AutoTimer] interval like the flow does (2.5 rounds), although no
     * rounds run in this mode; this task republishes every 5 minutes and the client sends pings anyway. */
    bool started = noFlowMQTT->Start(interval);

    /* No rounds run: round interval 0 (Start() set it from [AutoTimer]); it is not published (no-flow mode) */
    mqttServer_setParameter(noFlowPostProcessing->GetNumbers(), (int)(interval * 60 * 2.5), 0);

    if (started) {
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
        mqttServer_setDiscoveryScheduledCallback(NULL);
        mqttServer_setNoFlowMode(false);
        freeNoFlowObjects();
        return false;
    }

    return true;
}


static void task_MQTTNoFlow(void *pvParameter)
{
    /* Config file access and client start run here, not on app_main's small stack */
    if (!startMQTTNoFlow()) {
        xHandleTaskMQTTNoFlow = NULL;
        vTaskDelete(NULL);
        return;
    }

    bool stackLogged = false;

    while (true) {
        /* Woken by the connect callback, else republish periodically */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(MQTT_NO_FLOW_REPUBLISH_INTERVAL_MS));

        if (publishNoFlowState() && !stackLogged) {
            stackLogged = true;
            LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "task_MQTTNoFlow: lowest free stack " +
                    std::to_string(uxTaskGetStackHighWaterMark(NULL)) + " of " + std::to_string(MQTT_NO_FLOW_TASK_STACK_SIZE) + " bytes");
        }
    }
}


void MQTTStartWithoutFlow(void)
{
    if (noFlowStartRequested) {   // Only once
        return;
    }

    if (getSystemStatus() == 0) {   // Defensive: without any error flag the flow runs and owns MQTT
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No system error, MQTT is left to the flow");
        return;
    }

    noFlowStartRequested = true;

    BaseType_t xReturned = xTaskCreate(&task_MQTTNoFlow, "task_MQTTNoFlow", MQTT_NO_FLOW_TASK_STACK_SIZE, NULL,
                                       tskIDLE_PRIORITY + 1, &xHandleTaskMQTTNoFlow);
    if (xReturned != pdPASS) {
        xHandleTaskMQTTNoFlow = NULL;
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Creation of task_MQTTNoFlow failed, MQTT not started");
    }
}


bool MQTTNoFlowActive(void)
{
    return (xHandleTaskMQTTNoFlow != NULL);
}

#endif //ENABLE_MQTT
