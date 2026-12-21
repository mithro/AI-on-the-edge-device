// Host fake of jomjol_logfile/ClassLogFile.h: records the lines storage_service logs and, like
// the real one, passes them on to storage_text_append("message", ...).
#pragma once
#include <string>
#include <vector>
#include "esp_log.h"

class ClassLogFile {
public:
    void WriteToFile(esp_log_level_t level, std::string tag, std::string message);
    std::vector<std::string> lines;
};
extern ClassLogFile LogFile;
