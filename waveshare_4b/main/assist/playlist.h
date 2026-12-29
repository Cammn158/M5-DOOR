#pragma once

#include <deque>
#include <string>
#include <vector>

// Which song comes next, with the rules of Player in pi_assistant/assistant/music.py. Plain logic, no lock.
namespace assist {

class Playlist {
public:
    static constexpr int kAutoplay = 5;         // related songs that follow by themselves
    static constexpr size_t kRemembered = 30;   // so that related songs do not go round in circles

    struct Want {
        std::string query;       // "" = something like the last song
        bool by_itself = false;  // nobody asked for it: a failure is not worth telling
    };

    void play_now(const std::string& query) { queue_.push_front(query); }  // before anything that is waiting
    void add(const std::string& query) { queue_.push_back(query); }
    void skip() {
        if (queue_.empty()) queue_.push_back("");
    }
    void clear() {
        queue_.clear();
        related_ = 0;
    }
    bool take_next(Want* out);  // false = nothing left to play
    void started(const std::string& id);

    bool waiting() const { return !queue_.empty(); }
    std::vector<std::string> titles() const;                       // what was asked for and still has to be played
    const std::deque<std::string>& played() const { return played_; }  // ids, oldest first

private:
    std::deque<std::string> queue_, played_;
    int related_ = 0;
};

}  // namespace assist
