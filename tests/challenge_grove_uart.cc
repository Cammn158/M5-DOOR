// Gate 2 Challenger: AtomS3R-Cam Grove UART Protocol & FaceStore Fuzz/Boundary Tests
// Compile & run standalone:
//   g++ -std=c++17 -Wall -Wextra -Iatoms3r_cam/main tests/challenge_grove_uart.cc atoms3r_cam/main/grove_uart_proto.cc atoms3r_cam/main/face_store.cc -o challenge_grove_uart.exe

#include "face_store.h"
#include "grove_uart_proto.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace atoms3r;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                              \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
      ++g_failures;                                                                   \
    }                                                                                 \
  } while (0)

std::vector<float> make_unit_embed(int seed, uint16_t dim = 64) {
  std::vector<float> v(dim, 0.0f);
  v[seed % dim] = 1.0f;
  v[(seed * 7 + 3) % dim] = 0.5f;
  return v;
}

void test_truncated_and_fragmented_lines() {
  FaceStore store;
  CHECK(store.Init(nullptr), "FaceStore init");
  std::vector<std::string> tx;
  GroveUartProto proto(store, [&](const std::string& line) { tx.push_back(line); });

  // 1. Truncated line without newline -> must NOT emit until '\n' arrives
  const char* part1 = "{\"evt\":";
  proto.FeedBytes(reinterpret_cast<const uint8_t*>(part1), std::strlen(part1));
  CHECK(tx.empty(), "Truncated fragment without newline must not dispatch");

  // Finish truncated invalid line with newline -> emits invalid_json/missing_cmd error cleanly
  const char* nl = "\n";
  proto.FeedBytes(reinterpret_cast<const uint8_t*>(nl), 1);
  CHECK(tx.size() == 1 && tx[0].find("\"evt\":\"err\"") != std::string::npos,
        "Terminated invalid JSON emits err");
  tx.clear();

  // 2. Byte-by-byte fragmented valid ping command with \r\n and leading empty lines
  const char* stream = "\r\n\n  \r\n{\"cmd\":\"ping\"}\r\n";
  for (size_t i = 0; i < std::strlen(stream); ++i) {
    proto.FeedBytes(reinterpret_cast<const uint8_t*>(&stream[i]), 1);
  }
  CHECK(tx.size() == 1 && tx[0] == "{\"evt\":\"pong\",\"fw\":\"1.0\",\"faces\":0}\n",
        "Byte-by-byte fragmented ping succeeds");
  tx.clear();

  // 3. Oversized line > kMaxUartRxLine (1024) must trigger line_too_long and recover on next line
  std::string huge(kMaxUartRxLine + 128, 'A');
  huge.push_back('\n');
  proto.FeedBytes(reinterpret_cast<const uint8_t*>(huge.data()), huge.size());
  CHECK(tx.size() == 1 && tx[0] == "{\"evt\":\"err\",\"msg\":\"line_too_long\"}\n",
        "Oversized line emits line_too_long");
  tx.clear();

  const char* recover = "{\"cmd\":\"ping\"}\n";
  proto.FeedBytes(reinterpret_cast<const uint8_t*>(recover), std::strlen(recover));
  CHECK(tx.size() == 1 && tx[0].find("\"evt\":\"pong\"") != std::string::npos,
        "Recovers cleanly after oversized line");
}

void test_20_faces_streaming_and_full_cap() {
  FaceStore store;
  CHECK(store.Init(nullptr), "FaceStore init");

  for (int i = 1; i <= static_cast<int>(kDoorMaxFaces); ++i) {
    std::string name = "Member_" + std::to_string(i);
    auto emb = make_unit_embed(i);
    int out_id = 0;
    EnrollStatus st = store.Enroll(name.c_str(), emb.data(), static_cast<uint16_t>(emb.size()), &out_id);
    CHECK(st == EnrollStatus::Ok && out_id == i, "Enroll up to 20 faces");
  }
  CHECK(store.Count() == 20, "Store count == 20");

  // 21st enroll must fail with Full
  auto emb21 = make_unit_embed(21);
  int id21 = 0;
  EnrollStatus st21 = store.Enroll("Overflow", emb21.data(), static_cast<uint16_t>(emb21.size()), &id21);
  CHECK(st21 == EnrollStatus::Full, "21st enroll rejected as Full");

  std::vector<std::string> tx;
  bool enroll_cb_called = false;
  GroveUartProto proto(
      store,
      [&](const std::string& line) { tx.push_back(line); },
      [&](const std::string&) { enroll_cb_called = true; });

  // Enroll command when full must emit {"evt":"enrolled","ok":false,"err":"full"}
  proto.ProcessLine("{\"cmd\":\"enroll\",\"name\":\"Extra\"}");
  CHECK(!enroll_cb_called, "Enroll callback not invoked when full");
  CHECK(tx.size() == 1 && tx[0] == "{\"evt\":\"enrolled\",\"ok\":false,\"err\":\"full\"}\n",
        "UART enroll rejected with err=full");
  tx.clear();

  // Streaming list of 20 faces -> 20 list_item + 1 list_end
  proto.ProcessLine("{\"cmd\":\"list\"}");
  CHECK(tx.size() == 21, "Streaming list emits 20 list_item + 1 list_end");
  for (size_t i = 0; i < 20; ++i) {
    std::string expected_prefix = "{\"evt\":\"list_item\",\"id\":" + std::to_string(i + 1) + ",";
    CHECK(tx[i].rfind(expected_prefix, 0) == 0, "list_item prefix matches");
    CHECK(tx[i].back() == '\n', "list_item newline terminated");
  }
  CHECK(tx[20] == "{\"evt\":\"list_end\",\"count\":20}\n", "list_end count == 20");
}

void test_json_special_chars_and_utf8() {
  FaceStore store;
  CHECK(store.Init(nullptr), "FaceStore init");
  std::vector<std::string> tx;
  std::string captured_name;
  GroveUartProto proto(
      store,
      [&](const std::string& line) { tx.push_back(line); },
      [&](const std::string& name) {
        captured_name = name;
        auto emb = make_unit_embed(1);
        int id = 0;
        store.Enroll(name.c_str(), emb.data(), static_cast<uint16_t>(emb.size()), &id);
        tx.push_back(GroveUartProto::FormatEnrolledOk(id, name.c_str()));
      });

  // Name containing quotes, backslash, newline, tab, and Vietnamese UTF-8
  const char* cmd_line =
      "{\"cmd\":\"enroll\",\"name\":\"An \\\"Lab\\\" \\\\ \\n\\t\\u0041\"}";
  proto.ProcessLine(cmd_line);
  CHECK(captured_name == "An \"Lab\" \\ \n\tA", "Unescaped JSON special chars match");
  CHECK(tx.size() == 1, "Enrolled response emitted");
  CHECK(tx[0] == "{\"evt\":\"enrolled\",\"ok\":true,\"id\":1,\"name\":\"An \\\"Lab\\\" \\\\ \\n\\tA\"}\n",
        "Escaped JSON special chars round-trip safely without breaking NDJSON");
  tx.clear();

  // FormatMatch with special chars must remain single-line valid JSON
  std::string match_line = GroveUartProto::FormatMatch(1, "B\\\"\n\r\tC", 0.987f);
  CHECK(match_line.find('\n') == match_line.size() - 1, "FormatMatch has only trailing newline");
  CHECK(match_line == "{\"evt\":\"match\",\"id\":1,\"name\":\"B\\\\\\\"\\n\\r\\tC\",\"conf\":0.99}\n",
        "FormatMatch escapes special chars");

  // UTF-8 multi-byte boundary safety in CopyUtf8Safe (31-byte limit)
  // 'á' in UTF-8 is 2 bytes (0xC3 0xA1); 15 * 2 = 30 bytes + 1 'á' would cross 31-byte cap
  std::string vn(30, 'a');
  vn += "\xC3\xA1";  // byte 30 is 0xC3, byte 31 is 0xA1 -> must NOT split!
  char dst[32]{};
  FaceStore::CopyUtf8Safe(dst, sizeof(dst), vn.c_str());
  CHECK(std::strlen(dst) == 30, "CopyUtf8Safe does not split trailing multi-byte UTF-8 char");
}

void test_malformed_and_id_injection() {
  FaceStore store;
  CHECK(store.Init(nullptr), "FaceStore init");
  std::vector<std::string> tx;
  GroveUartProto proto(store, [&](const std::string& line) { tx.push_back(line); });

  const char* bad_cmds[] = {
      "{}",
      "{\"cmd\":\"\"}",
      "{\"cmd\":123}",
      "{\"cmd\":\"delete\",\"id\":0}",
      "{\"cmd\":\"delete\",\"id\":-1}",
      "{\"cmd\":\"delete\",\"id\":1.5}",
      "{\"cmd\":\"delete\",\"id\":\"1\"}",
      "{\"cmd\":\"enroll\",\"name\":\"   \\t  \"}",
      "{\"cmd\":\"unknown_op\"}",
      "{\"cmd\":\"ping\" trailing",
      "{\"cmd\":\"enroll\",\"name\":\"raw\nnewline\"}",
  };
  for (const char* c : bad_cmds) {
    tx.clear();
    proto.ProcessLine(c);
    CHECK(tx.size() == 1 && tx[0].find("\"evt\":\"err\"") != std::string::npos,
          "Malformed/injected command rejected with err");
  }
}

}  // namespace

int main() {
  test_truncated_and_fragmented_lines();
  test_20_faces_streaming_and_full_cap();
  test_json_special_chars_and_utf8();
  test_malformed_and_id_injection();

  if (g_failures == 0) {
    std::printf("PASS: challenge_grove_uart (all probes passed)\n");
    return 0;
  }
  std::fprintf(stderr, "FAIL: challenge_grove_uart (%d failures)\n", g_failures);
  return 1;
}
