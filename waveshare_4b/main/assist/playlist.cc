#include "assist/playlist.h"

namespace assist {

bool Playlist::take_next(Want* out) {
    *out = {};
    if (!queue_.empty()) {
        out->query = std::move(queue_.front());
        queue_.pop_front();
        if (!out->query.empty()) related_ = kAutoplay;
        return true;
    }
    if (related_ <= 0) return false;
    --related_;
    out->by_itself = true;
    return true;
}

void Playlist::started(const std::string& id) {
    if (id.empty()) return;
    played_.push_back(id);
    if (played_.size() > kRemembered) played_.pop_front();
}

std::vector<std::string> Playlist::titles() const {
    std::vector<std::string> out;
    for (const std::string& q : queue_) {
        if (!q.empty()) out.push_back(q);
    }
    return out;
}

}  // namespace assist
