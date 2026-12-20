# Vendored esp_littlefs

- Upstream: https://github.com/joltwallet/esp_littlefs
- Tag: v1.23.4 (commit 999328e76f1af43e8c12ba5e26dbce48a757eb9c, 1 Dec 2026)
- Submodule src/littlefs: https://github.com/littlefs-project/littlefs
  v2.11.3 (commit 6cb4e86540eca0d9ba62500a298385c9d863c8be)
- idf_component.yml requires only `idf >= 5.0`, so the component builds with
  IDF_COMPONENT_MANAGER=0 (ESP-IDF 5.3.1 here). Component name is the directory name,
  `esp_littlefs`.

Removed to keep the copy small (not needed for the firmware build): .git*, .github,
example/, test/, test_apps/, testdir/, Makefile, component.mk, library.json,
partition_table_unit_test_app.csv, sdkconfig.defaults, and from src/littlefs: tests/, bd/,
runners/, benches/, scripts/, Makefile. No source files were changed.

To update: clone the new tag with `--recurse-submodules`, copy over this directory, and remove
the same paths again.
