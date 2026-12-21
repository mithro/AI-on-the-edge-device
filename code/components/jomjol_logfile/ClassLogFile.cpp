#include "ClassLogFile.h"
#include "time_sntp.h"
#include "esp_log.h"
#include <string.h>
#include <algorithm>

#include "Helper.h"
#include "../../include/defines.h"
#include "syslog.h" // fork: remote syslog + RAM log ring (jomjol_syslog)
#include "storage_service.h" // fork: preallocated text slots on card partition 2 (jomjol_storage)

static const char *TAG = "LOGFILE";

// Text kinds in /sdcard/log/manifest.txt (card partition 2).
static const char LOG_KIND_MESSAGE[] = "message";
static const char LOG_KIND_DATA[] = "data";

ClassLogFile LogFile;


// Card writes (message log, data CSV) only with a usable card: not with SYSTEM_STATUS_SDCARD_MISSING
// (no card / no answer) or SYSTEM_STATUS_SDCARD_CHECK_BAD (partition missing or R/W check failed).
// RAM-only check; storage_service also refuses a card that failed while running.
static bool cardWritesAllowed(void)
{
    return !isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) && !isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD);
}


void ClassLogFile::WriteHeapInfo(std::string _id)
{
    if (loglevel >= ESP_LOG_DEBUG) {
        std::string _zw =  _id + "\t" + getESPHeapInfo();
        WriteToFile(ESP_LOG_DEBUG, "HEAP", _zw);
    }
}


void ClassLogFile::WriteToData(std::string _timestamp, std::string _name, std::string  _ReturnRawValue, std::string  _ReturnValue, std::string  _ReturnPreValue, std::string  _ReturnRateValue, std::string  _ReturnChangeAbsolute, std::string  _ErrorMessageText, std::string  _digit, std::string  _analog)
{
    ESP_LOGD(TAG, "Start WriteToData");

    // Same CSV line as upstream's data_YYYY-MM-DD.csv (no separator before digit / analog).
    std::string line = _timestamp + "," + _name + "," + _ReturnRawValue + "," + _ReturnValue + "," +
                       _ReturnPreValue + "," + _ReturnRateValue + "," + _ReturnChangeAbsolute + "," +
                       _ErrorMessageText + _digit + _analog;

    // Appended to today's preallocated "data" slot (RAM block, written in whole blocks). True
    // also when the line only went into the RAM line queue (clock not set yet, card busy): the
    // tick task writes it later. With no card or a failed card, a full queue or a full slot the
    // line is dropped (and counted by the writer).
    if (!cardWritesAllowed() || !storage_text_append(LOG_KIND_DATA, line.c_str(), line.size())) {
        ESP_LOGD(TAG, "Data line not stored (no card, queue full or slot full)");
    }
}


void ClassLogFile::setLogLevel(esp_log_level_t _logLevel)
{
    std::string levelText;

    // Print log level to log file
    switch(_logLevel) {            
        case ESP_LOG_WARN:
            levelText = "WARNING";
            break;
            
        case ESP_LOG_INFO:
            levelText = "INFO";
            break;
            
        case ESP_LOG_DEBUG:
            levelText = "DEBUG";
            break;
    
        case ESP_LOG_ERROR:
        default:
            levelText = "ERROR";
            break;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Set log level to " + levelText);

    // set new log level
    loglevel = _logLevel;
    syslog_set_file_level(_logLevel); // fork (jomjol_syslog): RAM log ring keeps this level too

    /*
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Test");
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Test");
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Test");
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Test");
    */
}


// Retention is the slot count of the card (a ring of days): report a configured value once.
static void report_retention(const char *key, const char *kind, unsigned short configured, bool &reported)
{
    if (reported) {
        return;
    }
    unsigned slots = storage_text_slots(kind);
    if (slots == 0) {
        return;   // no card / no such slot kind yet: nothing to compare with
    }
    reported = true;
    LogFile.WriteToFile(configured == slots ? ESP_LOG_INFO : ESP_LOG_WARN, TAG,
                        std::string(key) + " = " + std::to_string(configured) + " is not used: the " +
                        kind + " log keeps the last " + std::to_string(slots) +
                        " days (slot count of the card, set when the card is prepared)");
}


void ClassLogFile::SetLogFileRetention(unsigned short _LogFileRetentionInDays){
    static bool reported = false;
    logFileRetentionInDays = _LogFileRetentionInDays;
    report_retention("LogfilesRetention", LOG_KIND_MESSAGE, logFileRetentionInDays, reported);
}


void ClassLogFile::SetDataLogRetention(unsigned short _DataLogRetentionInDays){
    static bool reported = false;
    dataLogRetentionInDays = _DataLogRetentionInDays;
    report_retention("DataFilesRetention", LOG_KIND_DATA, dataLogRetentionInDays, reported);
}


void ClassLogFile::SetDataLogToSD(bool _doDataLogToSD){
    doDataLogToSD = _doDataLogToSD;
}


bool ClassLogFile::GetDataLogToSD(){
    return doDataLogToSD;
}


void ClassLogFile::WriteToFile(esp_log_level_t level, std::string tag, std::string message, bool _time)
{
    time_t rawtime;
    struct tm timeinfo;

    std::string ntpTime = "";

    time(&rawtime);
    localtime_r(&rawtime, &timeinfo);

    std::replace(message.begin(), message.end(), '\n', ' '); // Replace all newline characters

    // fork (jomjol_syslog): every line goes to the RAM ring / remote syslog, filtered by the
    // [Syslog] Level, before and independent of the SD card below.
    syslog_log(level, tag.c_str(), message.c_str());

    if (tag != "") {
        ESP_LOG_LEVEL(level, tag.c_str(), "%s", message.c_str());
        message = "[" + tag + "] " + message;
    }
    else {
        ESP_LOG_LEVEL(level, "", "%s", message.c_str());
    }
    

    if (level > loglevel) {// Only write to file if loglevel is below threshold
        return;
    }


    if (_time)
    {
        char logLineDate[30];
        strftime(logLineDate, sizeof(logLineDate), "%Y-%m-%dT%H:%M:%S", &timeinfo);
        ntpTime = std::string(logLineDate);
    }

    std::string loglevelString; 
    switch(level) {
        case  ESP_LOG_ERROR:
            loglevelString = "ERR";
            break;
        case  ESP_LOG_WARN:
            loglevelString = "WRN";
            break;
        case  ESP_LOG_INFO:
            loglevelString = "INF";
            break;
        case  ESP_LOG_DEBUG:
            loglevelString = "DBG";
            break;
        case  ESP_LOG_VERBOSE:
            loglevelString = "VER";
            break;
        case  ESP_LOG_NONE:
        default:
            loglevelString = "NONE";
            break;
    }

    std::string formatedUptime = getFormatedUptime(true);

    // Same line format as upstream's log_YYYY-MM-DD.txt ('\n' added by the writer).
    std::string fullmessage = "[" + formatedUptime + "] "  + ntpTime + "\t<" + loglevelString + ">\t" + message;

    // No usable SD card (missing, or failed the R/W check at boot): skip the card write. Each write on a
    // failing card can block the caller (e.g. the single httpd task) for seconds. The syslog RAM ring
    // and remote syslog above still get the line.
    if (!cardWritesAllowed()) {
        storage_service_discard_pending(); // card unusable: free lines queued before storage init
        return;
    }

    // fork (jomjol_storage): appended to today's preallocated "message" slot on card partition 2
    // (RAM block, written in whole blocks, flushed every 60 s). No FatFS file is opened and this
    // task never waits for card I/O: a line that cannot go into the RAM block at once (clock not
    // set yet, before storage init, card busy, day not opened yet) waits in an 8 KiB RAM queue
    // and is written by the storage tick task. Lines logged before the time sync keep their
    // uptime marker and 1970 time and are written right before the first lines after the sync.
    // With no card or a failed card the line is not stored; the syslog RAM ring above has it.
    storage_text_append(LOG_KIND_MESSAGE, fullmessage.c_str(), fullmessage.size());
}


void ClassLogFile::WriteToFile(esp_log_level_t level, std::string tag, std::string message) {
    LogFile.WriteToFile(level, tag, message, true);
}


ClassLogFile::ClassLogFile()
{
    logFileRetentionInDays = 3;
    dataLogRetentionInDays = 3;
    doDataLogToSD = true;
    loglevel = ESP_LOG_INFO;
}
