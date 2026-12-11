/*
 * SPDX-FileCopyrightText: 2026
 * SPDX-License-Identifier: Apache-2.0
 */
#include "esp_brookesia_app_launcher_order.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstddef>
#include <limits>
#include <unordered_set>
#include <utility>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif

namespace esp_brookesia::systems::phone {

LauncherOrderModel::LauncherOrderModel(size_t icons_per_page)
    : _icons_per_page(icons_per_page == 0 ? 1 : icons_per_page)
{
}

void LauncherOrderModel::setIconsPerPage(size_t icons_per_page)
{
    _icons_per_page = std::max<size_t>(1, icons_per_page);
}

void LauncherOrderModel::clear()
{
    _entries.clear();
}

bool LauncherOrderModel::registerIcon(int id, const char *name)
{
    if (name == nullptr || findIndexById(id) >= 0) {
        return false;
    }
    _entries.push_back(Entry{id, std::string(name)});
    return true;
}

bool LauncherOrderModel::unregisterIcon(int id)
{
    const int idx = findIndexById(id);
    if (idx < 0) {
        return false;
    }
    _entries.erase(_entries.begin() + static_cast<std::ptrdiff_t>(idx));
    return true;
}

size_t LauncherOrderModel::pageCount(size_t min_pages) const
{
    const size_t pages = (_entries.size() + _icons_per_page - 1) / _icons_per_page;
    return std::max(min_pages, pages);
}

std::vector<int> LauncherOrderModel::orderedIds() const
{
    std::vector<int> ids;
    ids.reserve(_entries.size());
    for (const auto &entry : _entries) {
        ids.push_back(entry.id);
    }
    return ids;
}

int LauncherOrderModel::findIndexById(int id) const
{
    for (size_t i = 0; i < _entries.size(); ++i) {
        if (_entries[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int LauncherOrderModel::idAt(size_t index) const
{
    if (index >= _entries.size()) {
        return -1;
    }
    return _entries[index].id;
}

size_t LauncherOrderModel::pageOfIndex(size_t index) const
{
    return index / _icons_per_page;
}

size_t LauncherOrderModel::slotInPageOfIndex(size_t index) const
{
    return index % _icons_per_page;
}

bool LauncherOrderModel::moveSlot(size_t from_index, size_t to_index)
{
    if (from_index >= _entries.size() || to_index >= _entries.size() || from_index == to_index) {
        return false;
    }
    Entry moved = std::move(_entries[from_index]);
    _entries.erase(_entries.begin() + static_cast<std::ptrdiff_t>(from_index));
    _entries.insert(_entries.begin() + static_cast<std::ptrdiff_t>(to_index), std::move(moved));
    return true;
}

int LauncherOrderModel::hitTestSlot(int page_index, int local_x, int local_y,
                                    int table_w, int table_h, int cell_w, int cell_h,
                                    int pad_col, int pad_row) const
{
    if (_entries.empty() || page_index < 0 || cell_w <= 0 || cell_h <= 0 ||
        table_w <= 0 || table_h <= 0) {
        return -1;
    }

    const int cols = std::max(1, table_w / cell_w);
    const int rows = std::max(1, table_h / cell_h);

    int best_c = 0;
    int best_dx = std::numeric_limits<int>::max();
    for (int c = 0; c < cols; ++c) {
        const int center_x = pad_col + c * (cell_w + pad_col) + cell_w / 2;
        const int dx = std::abs(local_x - center_x);
        if (dx < best_dx) {
            best_dx = dx;
            best_c = c;
        }
    }

    int best_r = 0;
    int best_dy = std::numeric_limits<int>::max();
    for (int r = 0; r < rows; ++r) {
        const int center_y = pad_row + r * (cell_h + pad_row) + cell_h / 2;
        const int dy = std::abs(local_y - center_y);
        if (dy < best_dy) {
            best_dy = dy;
            best_r = r;
        }
    }

    size_t slot = static_cast<size_t>(page_index) * _icons_per_page +
                  static_cast<size_t>(best_r * cols + best_c);
    if (slot >= _entries.size()) {
        slot = _entries.size() - 1;
    }
    return static_cast<int>(slot);
}

std::string LauncherOrderModel::serializeNames() const
{
    std::string out;
    for (size_t i = 0; i < _entries.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        out += _entries[i].name;
    }
    return out;
}

bool LauncherOrderModel::applySavedNames(const std::string &serialized)
{
    if (_entries.empty() || serialized.empty()) {
        return false;
    }

    std::vector<std::string> saved_names;
    std::unordered_set<std::string> seen_names;
    size_t start = 0;
    while (start < serialized.size()) {
        size_t end = serialized.find('\n', start);
        if (end == std::string::npos) {
            end = serialized.size();
        }
        std::string line = serialized.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty() && seen_names.insert(line).second) {
            saved_names.push_back(std::move(line));
        }
        start = end + 1;
    }

    if (saved_names.empty()) {
        return false;
    }

    std::vector<bool> used(_entries.size(), false);
    std::vector<Entry> reordered;
    reordered.reserve(_entries.size());
    size_t matched_count = 0;

    for (const auto &name : saved_names) {
        for (size_t i = 0; i < _entries.size(); ++i) {
            if (!used[i] && _entries[i].name == name) {
                used[i] = true;
                reordered.push_back(_entries[i]);
                ++matched_count;
                break;
            }
        }
    }

    if (matched_count == 0) {
        return false;
    }

    for (size_t i = 0; i < _entries.size(); ++i) {
        if (!used[i]) {
            reordered.push_back(_entries[i]);
        }
    }

    _entries = std::move(reordered);
    return true;
}

bool LauncherOrderModel::loadFromNvs(const char *ns, const char *key)
{
#ifdef ESP_PLATFORM
    if (ns == nullptr || key == nullptr) {
        return false;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return false;
    }
    size_t required_size = 0;
    err = nvs_get_str(handle, key, nullptr, &required_size);
    if (err != ESP_OK || required_size <= 1) {
        nvs_close(handle);
        return false;
    }
    std::string buf(required_size, '\0');
    err = nvs_get_str(handle, key, &buf[0], &required_size);
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    if (!buf.empty() && buf.back() == '\0') {
        buf.pop_back();
    }
    return applySavedNames(buf);
#else
    (void)ns;
    (void)key;
    return false;
#endif
}

bool LauncherOrderModel::saveToNvs(const char *ns, const char *key) const
{
#ifdef ESP_PLATFORM
    if (ns == nullptr || key == nullptr) {
        return false;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return false;
    }
    const std::string data = serializeNames();
    err = nvs_set_str(handle, key, data.c_str());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
#else
    (void)ns;
    (void)key;
    return false;
#endif
}

} // namespace esp_brookesia::systems::phone
