// Card gate of the flow endpoints, see flow_card_gate.h
#include "flow_card_gate.h"

FlowCardState flowCardState(bool sdcardMissing, bool sdcardCheckBad)
{
    if (sdcardMissing)
    {
        return FLOW_CARD_MISSING;
    }
    if (sdcardCheckBad)
    {
        return FLOW_CARD_CHECK_BAD;
    }
    return FLOW_CARD_USABLE;
}

std::string flowCardUnusableMessage(FlowCardState state, const std::string &endpoint)
{
    switch (state)
    {
    case FLOW_CARD_MISSING:
        return "SD card missing: REST API " + endpoint + " not available";
    case FLOW_CARD_CHECK_BAD:
        return "SD card failed the card check: REST API " + endpoint + " not available";
    case FLOW_CARD_USABLE:
        break;
    }
    return "";
}

bool flowCardNeededForEditflowTask(const std::string &task)
{
    return (task == "test_take") || (task == "test_align") || (task == "copy") || (task == "cutref");
}
