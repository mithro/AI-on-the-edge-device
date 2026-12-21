// Host fake of ESP-IDF's sdmmc_cmd.h (sd_partitions.h only names the type).
#pragma once
struct sdmmc_card_t {
    int unused;
};
