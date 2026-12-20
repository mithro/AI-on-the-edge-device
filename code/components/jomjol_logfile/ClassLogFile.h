#pragma once

#ifndef CLASSLOGFILE_H
#define CLASSLOGFILE_H


#include <string>
#include "esp_log.h"


// fork (storage split): the message log and the data CSV no longer go to per-day files on the
// card. Each line is appended to the preallocated slot of its day on card partition 2 through
// storage_text_append() ("message" and "data" kinds, see jomjol_storage/storage_service.h).
// Retention is the card's slot count (a ring of days), so nothing is deleted any more.
// Readers: GET /api/v1/log?kind=message|data&day=YYYY-MM-DD and GET /api/v1/log/days.
class ClassLogFile
{
private:
    unsigned short logFileRetentionInDays;
    unsigned short dataLogRetentionInDays;
    bool doDataLogToSD;
    esp_log_level_t loglevel;
public:
    ClassLogFile();

    void WriteHeapInfo(std::string _id);

    void setLogLevel(esp_log_level_t _logLevel);
    // Parsed for compatibility (LogfilesRetention, DataFilesRetention): the number of days
    // kept is now the card's slot count; a differing value is reported once in the log.
    void SetLogFileRetention(unsigned short _LogFileRetentionInDays);
    void SetDataLogRetention(unsigned short _DataLogRetentionInDays);
    void SetDataLogToSD(bool _doDataLogToSD);
    bool GetDataLogToSD();

    void WriteToFile(esp_log_level_t level, std::string tag, std::string message, bool _time);
    void WriteToFile(esp_log_level_t level, std::string tag, std::string message);

    void WriteToData(std::string _timestamp, std::string _name, std::string  _ReturnRawValue, std::string  _ReturnValue, std::string  _ReturnPreValue, std::string  _ReturnRateValue, std::string  _ReturnChangeAbsolute, std::string  _ErrorMessageText, std::string  _digit, std::string  _analog);
};

extern ClassLogFile LogFile;

#endif //CLASSLOGFILE_H
