// Host tests of flow_card_gate.cpp (card state of the flow endpoints, 503 text, /doinit and /flow_start refusal,
// /editflow tasks that need a card, request path without query)
#include "flow_card_gate.h"

#include <cstdio>

static int failures = 0;

#define EXPECT(cond)                                                                                                 \
    do                                                                                                               \
    {                                                                                                                \
        if (!(cond))                                                                                                 \
        {                                                                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                              \
            failures++;                                                                                              \
        }                                                                                                            \
    } while (0)

static void testState(void)
{
    EXPECT(flowCardState(false, false, false) == FLOW_CARD_USABLE);
    EXPECT(flowCardState(true, false, false) == FLOW_CARD_MISSING);
    // A card that answers but failed the card check must not count as usable
    EXPECT(flowCardState(false, true, false) == FLOW_CARD_CHECK_BAD);
    // Nor a card that failed the folder check (mandatory folders / files or config.ini missing)
    EXPECT(flowCardState(false, false, true) == FLOW_CARD_FOLDERS_BAD);
    // Never set together by app_main; the missing card wins, then the card check
    EXPECT(flowCardState(true, true, false) == FLOW_CARD_MISSING);
    EXPECT(flowCardState(true, false, true) == FLOW_CARD_MISSING);
    EXPECT(flowCardState(true, true, true) == FLOW_CARD_MISSING);
    EXPECT(flowCardState(false, true, true) == FLOW_CARD_CHECK_BAD);
}

static void testMessage(void)
{
    EXPECT(flowCardUnusableMessage(FLOW_CARD_USABLE, "/doinit").empty());
    // Unchanged text for the missing card (scripts may look for it)
    EXPECT(flowCardUnusableMessage(FLOW_CARD_MISSING, "/doinit") == "SD card missing: REST API /doinit not available");
    EXPECT(flowCardUnusableMessage(FLOW_CARD_CHECK_BAD, "/json") ==
           "SD card failed the card check: REST API /json not available");
    EXPECT(flowCardUnusableMessage(FLOW_CARD_CHECK_BAD, "/editflow?task=copy") ==
           "SD card failed the card check: REST API /editflow?task=copy not available");
    EXPECT(flowCardUnusableMessage(FLOW_CARD_FOLDERS_BAD, "/value") ==
           "SD card failed the folder check (or config.ini missing): REST API /value not available");
}

static void testStartRefusal(void)
{
    // Usable card, no critical boot flag: /doinit and /flow_start may run (normal boot, setup mode, or only the
    // non-critical flags of the second byte such as CAM_FB_BAD)
    EXPECT(flowStartRefusalMessage(FLOW_CARD_USABLE, false, "/doinit").empty());
    // Critical flag other than the card ones (PSRAM_BAD, HEAP_TOO_SMALL, CAM_BAD): generic text
    EXPECT(flowStartRefusalMessage(FLOW_CARD_USABLE, true, "/doinit") ==
           "Flow not available (critical error at boot): REST API /doinit not available");
    EXPECT(flowStartRefusalMessage(FLOW_CARD_USABLE, true, "/flow_start") ==
           "Flow not available (critical error at boot): REST API /flow_start not available");
    // A card state names the card, also with the critical flag that the card flags themselves are part of
    EXPECT(flowStartRefusalMessage(FLOW_CARD_MISSING, true, "/doinit") ==
           "SD card missing: REST API /doinit not available");
    EXPECT(flowStartRefusalMessage(FLOW_CARD_CHECK_BAD, true, "/flow_start") ==
           "SD card failed the card check: REST API /flow_start not available");
    EXPECT(flowStartRefusalMessage(FLOW_CARD_FOLDERS_BAD, true, "/doinit") ==
           "SD card failed the folder check (or config.ini missing): REST API /doinit not available");
    // Defensive: a card state without the critical flag still refuses
    EXPECT(flowStartRefusalMessage(FLOW_CARD_FOLDERS_BAD, false, "/doinit") ==
           "SD card failed the folder check (or config.ini missing): REST API /doinit not available");
}

static void testUriPath(void)
{
    EXPECT(uriPathWithoutQuery("/setPreValue") == "/setPreValue");
    EXPECT(uriPathWithoutQuery("/setPreValue.html") == "/setPreValue.html");
    EXPECT(uriPathWithoutQuery("/setPreValue.html?numbers=main&value=1") == "/setPreValue.html");
    EXPECT(uriPathWithoutQuery("/setPreValue?") == "/setPreValue");
    EXPECT(uriPathWithoutQuery("/a?b?c") == "/a");
    EXPECT(uriPathWithoutQuery("").empty());
    EXPECT(uriPathWithoutQuery("?x=1").empty());
}

static void testEditflowTasks(void)
{
    EXPECT(flowCardNeededForEditflowTask("test_take"));
    EXPECT(flowCardNeededForEditflowTask("test_align"));
    EXPECT(flowCardNeededForEditflowTask("cutref"));
    // copy checks the card itself, only for its card copies (config.ini.new -> config.ini is flash only)
    EXPECT(!flowCardNeededForEditflowTask("copy"));
    // Answer without a card (empty lists) or only touch RAM
    EXPECT(!flowCardNeededForEditflowTask("namenumbers"));
    EXPECT(!flowCardNeededForEditflowTask("data"));
    EXPECT(!flowCardNeededForEditflowTask("tflite"));
    EXPECT(!flowCardNeededForEditflowTask("cam_settings"));
    EXPECT(!flowCardNeededForEditflowTask(""));
    EXPECT(!flowCardNeededForEditflowTask("Copy"));
    EXPECT(!flowCardNeededForEditflowTask("copy "));
}

int main(void)
{
    testState();
    testMessage();
    testStartRefusal();
    testEditflowTasks();
    testUriPath();

    if (failures != 0)
    {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("All flow_card_gate tests passed\n");
    return 0;
}
