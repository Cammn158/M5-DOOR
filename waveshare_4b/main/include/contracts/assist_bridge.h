#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <string>

#include "door_service.h"
#include "esp_err.h"

// What the panel does by itself, without the AI: music from YouTube (through the NUC Hub), alarms and reminders,
// and plain Vietnamese commands taken straight from the transcript. Same abilities as pi_assistant.
//
// Security: like the AI's files, nothing behind this header may open the door.

struct cJSON;

enum class AssistMusic : uint8_t { Off, Searching, Playing, Paused };

struct AssistView {
    AssistMusic music;
    bool paused_by_user;   // stays paused after a conversation
    char title[128];       // while searching: what is being looked for
    uint16_t position_s;
    uint16_t duration_s;   // 0 = unknown
    uint8_t waiting;       // songs in the queue
    char problem[112];     // why there is no music; "" = nothing to tell
    bool ringing;
    char alarm[224];
    uint8_t reminders;     // how many are waiting
    char next[224];        // the soonest one
};

esp_err_t assist_init(void);  // from app_main: reads the saved reminders from flash
void assist_tick_1s(void);    // from a task whose stack is in internal RAM: writes them
void assist_get_view(AssistView* out);

// Buttons
void assist_music_toggle_pause(void);
void assist_music_next(void);
void assist_music_stop(void);
void assist_silence_alarm(void);

// Touches that start something slow (network, lamp): one of the AI tools below, or "light" with on/color/brightness.
// It runs in the background; a newer one replaces one that has not started.
void assist_ask(const char* tool, const char* args_json);
bool assist_answer(std::string* text, bool* ok);  // true once, when it is done

struct AssistReminder {
    int id;
    char text[200];
};
size_t assist_list_reminders(AssistReminder* out, size_t max);  // the soonest first

// A doorbell or the intercom needs the speaker.
void assist_on_door_event(DoorUiEvent evt);
bool assist_music_active(void);

// ---- For the voice client ----
enum class AssistKind : uint8_t {
    None,     // for the AI
    Command,  // carried out here, the AI's answer is not needed
    Light,    // carried out here while the AI answers
};
struct AssistResult {
    bool ok;
    bool end;  // nothing more to say: do not listen for a next sentence
    char text[256];
};

AssistKind assist_understand(const char* text);  // remembers what to do
void assist_execute(AssistResult* out);          // a Command
void assist_start_light(void);                   // a Light, in the background
bool assist_finish_light(AssistResult* out);     // waits for it; false = there was none
bool assist_called_by_name(const char* text);
bool assist_is_code(const char* text);
bool assist_take_end(void);          // an AI tool asked to end the conversation
void assist_on_talk(bool talking);   // pauses the music and silences the alarm; returns when it is quiet
bool assist_is_ringing(void);

// AI tools
void assist_add_tools(cJSON* tools);
bool assist_call_tool(const char* name, const cJSON* args, char* out, size_t len, bool* ok);  // false = not one of these
