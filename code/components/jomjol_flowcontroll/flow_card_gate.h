// Card gate of the flow endpoints (fork, storage split): /doinit, /json, /value, /flow_start, /setPreValue and the
// /editflow tasks that run flow steps or use card files. Pure (no ESP-IDF), host tests in test/host.
#ifndef FLOW_CARD_GATE_H
#define FLOW_CARD_GATE_H

#include <string>

// The card state that decides whether the flow may run. Taken from the boot status flags, which app_main sets
// once, before the web server starts: SYSTEM_STATUS_SDCARD_MISSING (no card / no answer),
// SYSTEM_STATUS_SDCARD_CHECK_BAD (a partition missing or not mountable, or the card check failed) or
// SYSTEM_STATUS_FOLDER_CHECK_BAD (a mandatory folder or file missing: web pages, models or card folders, or
// config.ini / the settings partition in flash; only checked on a card that passed the card check). Each one is
// critical: app_main does not start the flow task, so no endpoint may start or initialise the flow either.
enum FlowCardState
{
    FLOW_CARD_USABLE = 0,
    FLOW_CARD_MISSING,     // SYSTEM_STATUS_SDCARD_MISSING (wins: app_main never sets it with the others)
    FLOW_CARD_CHECK_BAD,   // SYSTEM_STATUS_SDCARD_CHECK_BAD (wins over the folder check, which then does not run)
    FLOW_CARD_FOLDERS_BAD, // SYSTEM_STATUS_FOLDER_CHECK_BAD
};

FlowCardState flowCardState(bool sdcardMissing, bool sdcardCheckBad, bool folderCheckBad);

// Text of the 503 reply of an endpoint that needs a usable card ("" for FLOW_CARD_USABLE), e.g.
// "SD card missing: REST API /doinit not available".
std::string flowCardUnusableMessage(FlowCardState state, const std::string &endpoint);

// /doinit and /flow_start, which initialise or start the flow: "" if they may, else the text of their 503 reply.
// criticalBootError: any critical boot flag (first byte of the system status: the card flags above and
// SYSTEM_STATUS_PSRAM_BAD, SYSTEM_STATUS_HEAP_TOO_SMALL, SYSTEM_STATUS_CAM_BAD), with which app_main does not start
// the flow task. A card state other than FLOW_CARD_USABLE gives its card text (it names the cause); any other
// critical flag gives "Flow not available (critical error at boot): REST API <endpoint> not available".
std::string flowStartRefusalMessage(FlowCardState card, bool criticalBootError, const std::string &endpoint);

// /editflow?task=...: true for the tasks that always need a usable card (test_take / test_align run flow steps,
// cutref reads and writes card images). copy checks the card itself, only for the copies that use the card
// (server_path_editflow_copy: SERVER_PATH_COPY_CARD), so that config.ini.new -> config.ini in flash works without
// one. The list tasks (namenumbers, data, tflite) answer without a card, and cam_settings only changes the camera
// settings in RAM.
bool flowCardNeededForEditflowTask(const std::string &task);

// The path of a request URI, without its query ("/setPreValue.html?numbers=main" -> "/setPreValue.html"), for the
// endpoint named in a 503 text.
std::string uriPathWithoutQuery(const std::string &uri);

#endif // FLOW_CARD_GATE_H
