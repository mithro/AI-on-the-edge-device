// Host tests of flow_card_gate.cpp (card state of the flow endpoints, 503 text, /editflow tasks that need a card)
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
    EXPECT(flowCardState(false, false) == FLOW_CARD_USABLE);
    EXPECT(flowCardState(true, false) == FLOW_CARD_MISSING);
    // The reported gap: a card that answers but failed the card check must not count as usable
    EXPECT(flowCardState(false, true) == FLOW_CARD_CHECK_BAD);
    // Never set together by app_main; the missing card wins if they ever are
    EXPECT(flowCardState(true, true) == FLOW_CARD_MISSING);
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
}

static void testEditflowTasks(void)
{
    EXPECT(flowCardNeededForEditflowTask("test_take"));
    EXPECT(flowCardNeededForEditflowTask("test_align"));
    EXPECT(flowCardNeededForEditflowTask("copy"));
    EXPECT(flowCardNeededForEditflowTask("cutref"));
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
    testEditflowTasks();

    if (failures != 0)
    {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("All flow_card_gate tests passed\n");
    return 0;
}
