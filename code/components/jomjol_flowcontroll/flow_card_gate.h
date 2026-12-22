// Card gate of the flow endpoints (fork, storage split): /doinit, /json, /value, /flow_start, /setPreValue and the
// /editflow tasks that run flow steps or copy card files. Pure (no ESP-IDF), host tests in test/host.
#ifndef FLOW_CARD_GATE_H
#define FLOW_CARD_GATE_H

#include <string>

// The card state that decides whether the flow may run. Taken from the boot status flags, which app_main sets
// once: SYSTEM_STATUS_SDCARD_MISSING (no card / no answer) or SYSTEM_STATUS_SDCARD_CHECK_BAD (a partition missing
// or not mountable, or the card check failed). Either one is critical: app_main does not start the flow task, so
// no endpoint may start or initialise the flow either.
enum FlowCardState
{
    FLOW_CARD_USABLE = 0,
    FLOW_CARD_MISSING,   // SYSTEM_STATUS_SDCARD_MISSING (wins: the two are never set together)
    FLOW_CARD_CHECK_BAD, // SYSTEM_STATUS_SDCARD_CHECK_BAD
};

FlowCardState flowCardState(bool sdcardMissing, bool sdcardCheckBad);

// Text of the 503 reply of an endpoint that needs a usable card ("" for FLOW_CARD_USABLE), e.g.
// "SD card missing: REST API /doinit not available".
std::string flowCardUnusableMessage(FlowCardState state, const std::string &endpoint);

// /editflow?task=...: true for the tasks that need a usable card (test_take / test_align run flow steps, copy /
// cutref read and write card files). The list tasks (namenumbers, data, tflite) answer without a card, and
// cam_settings only changes the camera settings in RAM.
bool flowCardNeededForEditflowTask(const std::string &task);

#endif // FLOW_CARD_GATE_H
