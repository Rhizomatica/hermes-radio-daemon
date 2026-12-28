/* Additional WALE observations for PC-ALE's per-station database.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <unistd.h>
#include "ale_engine.h"

namespace {
class WaleHistory {
    using Key = std::pair<std::string, uint32_t>;
    std::map<Key, wale_quality> cells;
    static constexpr size_t capacity = 10000;
    static constexpr int64_t hour = 3600000;
    int64_t age = WALE_MAX_AGE_DEFAULT_H * hour;

    static int64_t latest(const wale_quality &q) {
        return std::max({q.rx_ms, q.peer_ms, q.missed_ms});
    }

    wale_quality &cell(const char *peer, uint32_t hz) {
        auto [it, added] = cells.try_emplace({peer, hz});
        if (added && cells.size() > capacity) {
            auto oldest = cells.end();
            for (auto p = cells.begin(); p != cells.end(); ++p)
                if (p != it && (oldest == cells.end() || latest(p->second) < latest(oldest->second)))
                    oldest = p;
            cells.erase(oldest);
        }
        it->second.hz = hz;
        return it->second;
    }

public:
    void max_age(unsigned hours) {
        if (hours && hours <= WALE_MAX_AGE_LIMIT_H)
            age = hours * hour;
    }

    bool fresh(int64_t when, int64_t now) const {
        return when > 0 && when <= now && now - when < age;
    }

    // WALE also contributes to PC-ALE. Its 32-bit copy must not
    // reappear as fresh 2G evidence when the millisecond clock wraps.
    bool recent_legacy(const char *peer, uint32_t hz, uint32_t stamp, int64_t now) const {
        auto it = cells.find({peer, hz});
        if (it != cells.end() && it->second.rx_ms && uint32_t(it->second.rx_ms) == stamp)
            return false;
        const uint32_t elapsed = uint32_t(now) - stamp;
        return stamp && fresh(now - elapsed, now);
    }

    void sample(const char *peer, uint32_t hz, float db, int64_t now, bool reverse) {
        auto &q = cell(peer, hz);
        auto &stamp = reverse ? q.peer_ms : q.rx_ms;
        auto &mean = reverse ? q.peer_db : q.rx_db;
        // A new sample gets half the weight. Never revive an expired average.
        mean = fresh(stamp, now) ? (mean + db) / 2 : db;
        stamp = now;
        if (reverse)
            q.missed_ms = 0; // a matching confirm proves the return path works
    }

    void missed(const char *peer, uint32_t hz, int64_t now) {
        cell(peer, hz).missed_ms = now;
    }

    wale_quality read(const char *peer, uint32_t hz, int64_t now) const {
        auto it = cells.find({peer, hz});
        wale_quality q = it == cells.end() ? wale_quality{} : it->second;
        q.hz = hz;
        if (!fresh(q.rx_ms, now)) q.rx_ms = 0;
        if (!fresh(q.peer_ms, now)) q.peer_ms = 0;
        // A later reception on this channel proves the peer is back.
        // Apply this on read so persisted misses follow the same rule.
        if (!fresh(q.missed_ms, now) || q.rx_ms > q.missed_ms) q.missed_ms = 0;
        return q;
    }

    // PC-ALE v1 reads exactly the entry count in its header. A length-tagged
    // tail preserves that format and keeps both parts in one atomic rename.
    // Older writers simply drop this optional history.
    void load(const std::string &path) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        constexpr int footer = 20; // "WALE-LQA1 " + 9 decimal bytes + newline
        const auto size = in.tellg();
        if (size < footer) return;
        in.seekg(-footer, std::ios::end);
        std::string tag;
        int n;
        if (!(in >> tag >> n) || tag != "WALE-LQA1" || n <= 0 ||
            n > int(capacity * 128) || n > size - std::streamoff(footer)) return;
        in.seekg(-footer - n, std::ios::end);
        std::string bytes(n, '\0');
        if (!in.read(bytes.data(), n)) return;
        std::istringstream rows(bytes);
        rows.imbue(std::locale::classic());
        std::map<Key, wale_quality> loaded;
        std::string peer;
        wale_quality q{};
        while (rows >> std::ws && !rows.eof()) {
            if (!(rows >> peer >> q.hz >> q.rx_ms >> q.rx_db >> q.peer_ms >> q.peer_db >> q.missed_ms)
                || !ale_address_valid(peer.c_str()) || !q.hz || loaded.size() >= capacity
                || q.rx_ms < 0 || q.peer_ms < 0 || q.missed_ms < 0
                || !std::isfinite(q.rx_db) || !std::isfinite(q.peer_db)) return;
            loaded[{peer, q.hz}] = q;
        }
        cells.swap(loaded);
    }

    template<class Controller>
    bool save(const std::string &path, const Controller &ctrl) const {
        std::string tmp = path + ".tmp.XXXXXX";
        int fd = mkstemp(tmp.data());
        if (fd < 0) return false;
        close(fd);
        bool ok = ctrl.save_lqa(tmp);
        if (ok && !cells.empty()) {
            std::ofstream out(tmp, std::ios::binary | std::ios::app);
            out.imbue(std::locale::classic());
            auto start = out.tellp();
            out << std::setprecision(9);
            for (const auto &[key, q] : cells)
                out << key.first << ' ' << q.hz << ' ' << q.rx_ms << ' ' << q.rx_db
                    << ' ' << q.peer_ms << ' ' << q.peer_db << ' ' << q.missed_ms << '\n';
            auto length = out.tellp() - start;
            out << "WALE-LQA1 " << std::setw(9) << std::setfill('0') << length << '\n';
            out.close();
            ok = bool(out);
        }
        if (ok && std::rename(tmp.c_str(), path.c_str()) == 0) return true;
        std::remove(tmp.c_str());
        return false;
    }
};
}
