// Host fake of jomjol_logfile/ClassLogFile.h: records the card log lines (the test checks some of them).
#pragma once
#include <string>
#include <vector>
#include "esp_log.h"

class ClassLogFile {
public:
    void WriteToFile(esp_log_level_t level, std::string tag, std::string message);
    void WriteHeapInfo(std::string _id);
    std::vector<std::string> lines; // "<level> <tag>: <message>", ERROR and WARN only
};
extern ClassLogFile LogFile;
