# Storage split: card partitions, settings partition, preallocated writers.
# SRC_DIRS picks up every .cpp in this directory, so work packages can add files.
# WP-B branch: esp_littlefs dropped from REQUIRES until WP-A vendors it (restore on merge).
idf_component_register(SRC_DIRS "."
                       INCLUDE_DIRS "."
                       REQUIRES fatfs sdmmc esp_driver_sdmmc esp_driver_gpio vfs nvs_flash esp_partition jomjol_logfile jomjol_helper)
