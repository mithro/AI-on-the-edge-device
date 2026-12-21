// Link fakes for storage_service.cpp in the path tests: only storage_path_protected() is used,
// so the card, log and clock fakes just say "no card".
#include <atomic>
#include <string>

#include "ClassLogFile.h"
#include "sd_block_device.h"
#include "sd_partitions.h"

bool g_fake_console = false;
std::atomic<int> g_fake_task_creates{0};
std::atomic<bool> g_fake_task_fail{false};
std::atomic<long long> g_fake_now{0};
ClassLogFile LogFile;

void ClassLogFile::WriteToFile(esp_log_level_t, std::string tag, std::string message)
{
    lines.push_back("[" + tag + "] " + message);
}
bool sd_partitions_card_failed(void)
{
    return false;
}
bool sd_partitions_is_mounted(storage_part_t)
{
    return false;
}
void sd_partitions_long_wait_enter(void)
{
}
void sd_partitions_long_wait_exit(void)
{
}
bool sd_partitions_long_wait(void)
{
    return false;
}
bool sd_partitions_card_present(void)
{
    return false;
}
bool SdExtentResolver::resolve(const std::string &, Extent &)
{
    return false;
}
ExtentResolver::Status SdExtentResolver::resolve_status(const std::string &, Extent &)
{
    return RESOLVE_ERROR;
}
SdExtentResolver *sd_extent_resolver(void)
{
    static SdExtentResolver r;
    return &r;
}
bool storage_read_file(const char *, std::string &, size_t, std::string &state)
{
    state = "missing";
    return false;
}
