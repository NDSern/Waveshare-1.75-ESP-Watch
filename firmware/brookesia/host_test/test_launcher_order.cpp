/*
 * SPDX-FileCopyrightText: 2026
 * SPDX-License-Identifier: Apache-2.0
 */
#include "esp_brookesia_app_launcher_order.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using esp_brookesia::systems::phone::LauncherOrderModel;

namespace {

const char *kBrookesiaApps[13] = {
    "Squareline",
    "Calculator",
    "Calendar",
    "Clock",
    "Compass",
    "Timer",
    "Weather",
    "Music",
    "Gallery",
    "Camera",
    "Settings",
    "Draw",
    "AIChats"
};

LauncherOrderModel makeDefault13()
{
    LauncherOrderModel model(4);
    for (int i = 0; i < 13; ++i) {
        assert(model.registerIcon(100 + i, kBrookesiaApps[i]));
    }
    return model;
}

void testRegistrationAndPages()
{
    LauncherOrderModel model(0);
    assert(model.getIconsPerPage() == 1);
    model.setIconsPerPage(0);
    assert(model.getIconsPerPage() == 1);
    model.setIconsPerPage(4);
    assert(model.getIconsPerPage() == 4);
    assert(model.empty());
    assert(model.pageCount(1) == 1);

    assert(!model.registerIcon(100, nullptr));
    for (int i = 0; i < 13; ++i) {
        assert(model.registerIcon(100 + i, kBrookesiaApps[i]));
    }
    assert(!model.registerIcon(100, "DuplicateId"));
    assert(model.size() == 13);
    assert(!model.empty());
    assert(model.pageCount() == 4); // 4 + 4 + 4 + 1
    assert(model.findIndexById(112) == 12);
    assert(model.findIndexById(999) == -1);
    assert(model.idAt(12) == 112);
    assert(model.idAt(13) == -1);
    assert(model.pageOfIndex(0) == 0);
    assert(model.slotInPageOfIndex(0) == 0);
    assert(model.pageOfIndex(3) == 0);
    assert(model.slotInPageOfIndex(3) == 3);
    assert(model.pageOfIndex(12) == 3);
    assert(model.slotInPageOfIndex(12) == 0);

    assert(model.unregisterIcon(105));
    assert(!model.unregisterIcon(105));
    assert(model.size() == 12);
    assert(model.pageCount() == 3);

    model.clear();
    assert(model.empty());
}

void testSamePageAndCrossPageMove()
{
    LauncherOrderModel model = makeDefault13();

    // Same-page moveSlot(0, 3)
    assert(!model.moveSlot(0, 0));
    assert(!model.moveSlot(13, 0));
    assert(!model.moveSlot(0, 13));
    assert(model.moveSlot(0, 3));
    assert(model.orderedIds() == (std::vector<int>{
        101, 102, 103, 100,
        104, 105, 106, 107,
        108, 109, 110, 111,
        112
    }));

    // Same-page moveSlot(3, 0) restores original order
    assert(model.moveSlot(3, 0));
    assert(model.orderedIds() == (std::vector<int>{
        100, 101, 102, 103,
        104, 105, 106, 107,
        108, 109, 110, 111,
        112
    }));

    // Cross-page moveSlot(12, 0): AIChats from page 3 slot 0 to page 0 slot 0, rippling all 4 pages
    assert(model.moveSlot(12, 0));
    assert(model.orderedIds() == (std::vector<int>{
        112, 100, 101, 102,
        103, 104, 105, 106,
        107, 108, 109, 110,
        111
    }));
    assert(model.entries()[0].name == "AIChats");
    assert(model.entries()[4].name == "Clock");
    assert(model.entries()[8].name == "Music");
    assert(model.entries()[12].name == "Draw");
}

void testHitTestSlot()
{
    LauncherOrderModel model = makeDefault13();

    const int table_w = 360;
    const int table_h = 300;
    const int cell_w = 140;
    const int cell_h = 140;
    const int pad_col = 26;
    const int pad_row = 6;

    // Invalid inputs
    assert(model.hitTestSlot(-1, 50, 50, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == -1);
    assert(model.hitTestSlot(0, 50, 50, 0, table_h, cell_w, cell_h, pad_col, pad_row) == -1);
    assert(model.hitTestSlot(0, 50, 50, table_w, table_h, 0, cell_h, pad_col, pad_row) == -1);

    // Cell centers on 360x300 with 140x140 cells, pad_col=26, pad_row=6:
    // col 0 center_x = 26 + 70 = 96;   col 1 center_x = 26 + 166 + 70 = 262
    // row 0 center_y = 6 + 70 = 76;    row 1 center_y = 6 + 146 + 70 = 222
    // Page 0 quadrants: 0, 1, 2, 3
    assert(model.hitTestSlot(0, 96, 76, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 0);
    assert(model.hitTestSlot(0, 262, 76, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 1);
    assert(model.hitTestSlot(0, 96, 222, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 2);
    assert(model.hitTestSlot(0, 262, 222, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 3);

    // Out-of-bounds local coords clamp to nearest quadrant
    assert(model.hitTestSlot(1, -20, -10, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 4);
    assert(model.hitTestSlot(1, 500, 500, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 7);

    // Partial page 3 (only index 12 exists): all 4 quadrants clamp to 12
    assert(model.hitTestSlot(3, 96, 76, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 12);
    assert(model.hitTestSlot(3, 262, 76, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 12);
    assert(model.hitTestSlot(3, 96, 222, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 12);
    assert(model.hitTestSlot(3, 262, 222, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == 12);

    LauncherOrderModel empty_model(4);
    assert(empty_model.hitTestSlot(0, 96, 76, table_w, table_h, cell_w, cell_h, pad_col, pad_row) == -1);
}

void testSerializationAndReconciliation()
{
    LauncherOrderModel model = makeDefault13();
    assert(model.moveSlot(12, 0));

    const std::string saved = model.serializeNames();
    LauncherOrderModel restored = makeDefault13();
    assert(restored.applySavedNames(saved));
    assert(restored.orderedIds() == model.orderedIds());

    // Resilience: deleted app ("RemovedApp"), duplicate ("AIChats"), CRLF, empty lines, and newly installed app ("NewWatchApp")
    LauncherOrderModel upgraded(4);
    assert(upgraded.registerIcon(200, "Squareline"));
    assert(upgraded.registerIcon(201, "Clock"));
    assert(upgraded.registerIcon(202, "AIChats"));
    assert(upgraded.registerIcon(203, "NewWatchApp"));

    const std::string legacy_blob = "AIChats\r\n\r\nRemovedApp\r\nAIChats\r\nClock\r\n";
    assert(upgraded.applySavedNames(legacy_blob));
    assert(upgraded.orderedIds() == (std::vector<int>{202, 201, 200, 203}));

    // Unmatched or empty serialized input returns false without modifying order
    assert(!upgraded.applySavedNames("NonExistent1\nNonExistent2"));
    assert(!upgraded.applySavedNames(""));
    assert(upgraded.orderedIds() == (std::vector<int>{202, 201, 200, 203}));

    // Host build NVS stubs return false cleanly
    assert(!upgraded.saveToNvs());
    assert(!upgraded.loadFromNvs());
}

} // namespace

int main()
{
    testRegistrationAndPages();
    testSamePageAndCrossPageMove();
    testHitTestSlot();
    testSerializationAndReconciliation();
    std::printf("test_launcher_order: all tests passed.\n");
    return 0;
}
