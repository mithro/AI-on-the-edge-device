# Storage split: card partitions, settings partition, preallocated writers.
# SRC_DIRS picks up every .cpp in this directory, so work packages can add files.
idf_component_register(SRC_DIRS "."
                       INCLUDE_DIRS "."
                       REQUIRES fatfs sdmmc vfs nvs_flash esp_partition jomjol_logfile jomjol_helper esp_littlefs)
