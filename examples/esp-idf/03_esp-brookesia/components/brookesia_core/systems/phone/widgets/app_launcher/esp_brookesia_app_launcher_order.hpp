/*
 * SPDX-FileCopyrightText: 2026
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace esp_brookesia::systems::phone {

class LauncherOrderModel {
public:
    struct Entry {
        int id;
        std::string name;
    };

    explicit LauncherOrderModel(size_t icons_per_page = 4);

    void setIconsPerPage(size_t icons_per_page);
    size_t getIconsPerPage() const { return _icons_per_page; }

    void clear();
    bool registerIcon(int id, const char *name);
    bool unregisterIcon(int id);

    size_t size() const { return _entries.size(); }
    bool empty() const { return _entries.empty(); }
    size_t pageCount(size_t min_pages = 1) const;

    const std::vector<Entry> &entries() const { return _entries; }
    std::vector<int> orderedIds() const;
    int findIndexById(int id) const;
    int idAt(size_t index) const;
    size_t pageOfIndex(size_t index) const;
    size_t slotInPageOfIndex(size_t index) const;

    // Shift-insert reorder: moves item at from_index to to_index, shifting intermediate items.
    // Returns true if order actually changed.
    bool moveSlot(size_t from_index, size_t to_index);

    // Maps local coordinates (0..table_w, 0..table_h) on page_index to a global index in [0, size()-1],
    // or returns -1 if empty / invalid. Clamps to size()-1 on a partially filled last page.
    int hitTestSlot(int page_index, int local_x, int local_y,
                    int table_w, int table_h, int cell_w, int cell_h,
                    int pad_col, int pad_row) const;

    // Deterministic newline-separated app names serialization & reconciliation.
    std::string serializeNames() const;
    bool applySavedNames(const std::string &serialized);

    // NVS persistence (no-op returning false when !defined(ESP_PLATFORM))
    bool loadFromNvs(const char *ns = "bs_launcher", const char *key = "app_order");
    bool saveToNvs(const char *ns = "bs_launcher", const char *key = "app_order") const;

private:
    size_t _icons_per_page;
    std::vector<Entry> _entries;
};

} // namespace esp_brookesia::systems::phone
