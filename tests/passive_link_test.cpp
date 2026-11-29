// Host-side test for the passive link splitter (components/eg4_modbus/eg4_modbus_frame.h).
//
//   make -C tests          # builds and runs
//
// eg4_link_frames.txt is a capture from the EG4-LL link port: the DIP-ID-1
// master polling slaves 2, 3 and 4 with FC03 0x0000 x45, one line per poll
// (request and, when the slave answered, its response concatenated).
//
// eg4_link_t13_frames.txt is the same bus after the Z02T13 front-board update
// (2026-10-20): the master now polls 0x0000 x54.

#include "../components/eg4_modbus/eg4_modbus_frame.h"
#include "../components/eg4_bms/eg4_bms_registers.h"

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace esphome::eg4_modbus;

static int failures = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                      \
    }                                                                  \
  } while (0)

static std::vector<uint8_t> hex_to_bytes(const std::string &hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
  return out;
}

// Reads "(timestamp) rs232 HEX" lines and concatenates the bytes, as the UART
// would deliver them.
static std::vector<size_t> line_offsets;

static std::vector<uint8_t> load_capture(const char *path, size_t *lines) {
  std::ifstream in(path);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", path);
    std::exit(2);
  }
  std::vector<uint8_t> stream;
  std::string line;
  *lines = 0;
  while (std::getline(in, line)) {
    std::istringstream ss(line);
    std::string ts, tag, hex;
    if (!(ss >> ts >> tag >> hex))
      continue;
    auto bytes = hex_to_bytes(hex);
    line_offsets.push_back(stream.size());
    stream.insert(stream.end(), bytes.begin(), bytes.end());
    (*lines)++;
  }
  return stream;
}

struct Result {
  std::map<uint8_t, int> requests, responses;
  int unpaired_responses = 0;
  int bad_start = 0;
  int bad_len = 0;
  int other_frames = 0;
  uint32_t dropped = 0;
  size_t left_over = 0;
  std::vector<uint8_t> first_payload_addr3;
};

// Feeds the stream in uneven chunks (as UART reads would arrive) and pairs
// responses with requests exactly like EG4Modbus::handle_passive_frame_().
static Result run(const std::vector<uint8_t> &stream, size_t payload_len = 90) {
  FrameSplitter splitter;
  RequestTracker tracker;
  Result r;
  static const size_t chunks[] = {1, 7, 64, 3, 33, 120, 5, 16};
  size_t pos = 0, k = 0;
  auto drain = [&](bool flush) {
    Frame f;
    while (splitter.next(f, flush)) {
      uint16_t start = MODBUS_START_REGISTER_UNKNOWN;
      const bool paired = tracker.pair(f, &start);
      if (f.type == FrameType::READ_REQUEST) {
        r.requests[f.address]++;
      } else if (f.type == FrameType::READ_RESPONSE) {
        if (!paired) {
          r.unpaired_responses++;
          continue;
        }
        r.responses[f.address]++;
        if (start != 0)
          r.bad_start++;
        if (f.payload_len != payload_len)
          r.bad_len++;
        if (f.address == 3 && r.first_payload_addr3.empty())
          r.first_payload_addr3.assign(f.payload, f.payload + f.payload_len);
      } else {
        r.other_frames++;
      }
    }
  };
  while (pos < stream.size()) {
    size_t n = std::min(chunks[k++ % (sizeof(chunks) / sizeof(chunks[0]))], stream.size() - pos);
    splitter.push(stream.data() + pos, n);
    pos += n;
    drain(false);
  }
  drain(true);  // line goes idle at the end of the capture
  r.dropped = splitter.dropped_bytes();
  r.left_over = splitter.buffered();
  return r;
}

static void test_crc() {
  const uint8_t req[] = {0x03, 0x03, 0x00, 0x00, 0x00, 0x2D, 0x84, 0x35};
  CHECK(crc16_modbus(req, 6) == 0x3584);
  CHECK(modbus_crc_ok(req, sizeof(req)));
}

static void test_capture(const std::vector<uint8_t> &stream, size_t lines) {
  Result r = run(stream);
  std::printf("capture: %zu lines, %zu bytes\n", lines, stream.size());
  for (uint8_t a : {2, 3, 4})
    std::printf("  addr %u: %d requests, %d paired responses\n", a, r.requests[a], r.responses[a]);
  std::printf("  unpaired=%d bad_start=%d bad_len=%d other=%d dropped=%u left=%zu\n", r.unpaired_responses,
              r.bad_start, r.bad_len, r.other_frames, (unsigned) r.dropped, r.left_over);

  int total_requests = 0;
  for (uint8_t a : {2, 3, 4}) {
    CHECK(r.requests[a] > 0);
    CHECK(r.responses[a] > 0);
    total_requests += r.requests[a];
  }
  CHECK((size_t) total_requests == lines);  // one request per poll line
  // The capture has 20/20/17 answers (pack 4 missed three polls).
  CHECK(r.responses[2] == 20);
  CHECK(r.responses[3] == 20);
  CHECK(r.responses[4] == 17);
  CHECK(r.requests.size() == 3);
  CHECK(r.unpaired_responses == 0);
  CHECK(r.bad_start == 0);
  CHECK(r.bad_len == 0);
  CHECK(r.other_frames == 0);
  CHECK(r.dropped == 0);
  CHECK(r.left_over == 0);

  // Spot-check the decode of the first answer from pack 3 against the map.
  const auto &p = r.first_payload_addr3;
  CHECK(p.size() == 90);
  if (p.size() == 90) {
    auto reg = [&](int i) { return (p[i * 2] << 8) | p[i * 2 + 1]; };
    CHECK(reg(0x00) == 0x14BB);                                         // 53.07 V
    CHECK((int16_t) reg(0x01) == -660);                                 // -6.60 A
    CHECK(reg(0x18) == 71);                                             // SOC
    CHECK(((uint32_t) reg(0x1D) << 16 | reg(0x1E)) == 298);              // cycles
    CHECK(((uint32_t) reg(0x1F) << 16 | reg(0x20)) / 3600000 == 280);    // full capacity Ah
    CHECK(reg(0x24) == 16);                                             // cell count
    CHECK(reg(0x25) == 2800);                                           // design capacity 280.0 Ah
  }
}

// Z02T13 link master: 0x00 x54 (108-byte answers). Registers 0x2D-0x35 are
// not the parameter block and must be dropped before the block is stored.
static void test_t13_capture(const std::vector<uint8_t> &stream, size_t lines) {
  Result r = run(stream, 108);
  std::printf("T13 capture: %zu lines, %zu bytes\n", lines, stream.size());
  int total_requests = 0;
  for (uint8_t a : {2, 3, 4}) {
    CHECK(r.responses[a] == 10);
    total_requests += r.requests[a];
  }
  CHECK((size_t) total_requests == lines);
  CHECK(r.unpaired_responses == 0);
  CHECK(r.bad_start == 0);
  CHECK(r.bad_len == 0);
  CHECK(r.other_frames == 0);
  CHECK(r.dropped == 0);
  CHECK(r.left_over == 0);

  const auto &p = r.first_payload_addr3;
  CHECK(p.size() == 108);
  if (p.size() == 108) {
    auto reg = [&](int i) { return (p[i * 2] << 8) | p[i * 2 + 1]; };
    CHECK(reg(0x00) == 5304);          // 53.04 V
    CHECK((int16_t) reg(0x01) == -1380);
    CHECK(reg(0x16) == 140);           // charge limit
    CHECK(reg(0x24) == 16);            // cell count
    CHECK(reg(0x26) == 0);             // nothing balancing
    CHECK(reg(0x27) == 200);           // discharge limit (undocumented)
    CHECK(reg(0x2E) == 0xFFFF);        // inside 0x2D-0x35: not thresholds
    CHECK(reg(0x35) == 0x0D02);
  }
  // Only 0x00-0x2C of the block is kept; other blocks are untouched.
  CHECK(esphome::eg4_bms::realtime_block_registers(0x00, 54) == 45);
  CHECK(esphome::eg4_bms::realtime_block_registers(0x00, 45) == 45);
  CHECK(esphome::eg4_bms::realtime_block_registers(0x12, 21) == 21);
  CHECK(esphome::eg4_bms::realtime_block_registers(0x2D, 91) == 91);
  CHECK(esphome::eg4_bms::realtime_block_registers(0x69, 11) == 11);
}

// Model/firmware/serial text on Z02T13, as read over the link bus on
// 2026-11-28: 0x69-0x74 zero, 0x75-0x77 "Z02T13", 0x78 = "A" + 0x04 on Z02T13A
// packs and 0xFFFF on Z02T13 packs, then 0xFFFF padding.
static void test_t13_text() {
  using esphome::eg4_bms::decode_firmware;
  using esphome::eg4_bms::is_revision_register;
  using esphome::eg4_bms::registers_to_ascii;

  const uint16_t t13a[4] = {0x5A30, 0x3254, 0x3133, 0x4104};
  const uint16_t t13[4] = {0x5A30, 0x3254, 0x3133, 0xFFFF};
  CHECK(decode_firmware(t13a) == "Z02T13A");
  CHECK(decode_firmware(t13) == "Z02T13");
  CHECK(is_revision_register(0x4104));
  CHECK(!is_revision_register(0xFFFF));

  // An older pack whose serial starts at 0x78 with printable digits: the
  // firmware must not pick up the serial's first characters.
  const uint16_t t03[4] = {0x5A30, 0x3254, 0x3033, 0x3136};
  CHECK(decode_firmware(t03) == "Z02T03");
  CHECK(!is_revision_register(0x3136));

  // The serial block on a Z02T13A pack is the revision letter plus padding,
  // which is why the component skips it when 0x78 is a revision register.
  const uint16_t serial_t13a[8] = {0x4104, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
  CHECK(registers_to_ascii(serial_t13a, 8) == "A");
  CHECK(is_revision_register(serial_t13a[0]));

  // The model block is all zero on Z02T13: nothing to publish.
  const uint16_t model_t13[11] = {};
  CHECK(registers_to_ascii(model_t13, 11).empty());
  // Model text in the Z02T03 format ("LFP-51.2V280Ah-V1.0", space padded).
  const uint16_t model_t03[11] = {0x4C46, 0x502D, 0x3531, 0x2E32, 0x5632, 0x3830, 0x4168, 0x2D56, 0x312E, 0x3020, 0x2020};
  CHECK(registers_to_ascii(model_t03, 11) == "LFP-51.2V280Ah-V1.0");
}

static void test_resync(const std::vector<uint8_t> &clean) {
  const Result baseline = run(clean);

  // Garbage that mimics frame starts: a valid address + FC03 with a large and
  // an odd byte count, a lone FC16 header, a reserved address, a bogus
  // exception, and a truncated copy of a real request.
  const std::vector<uint8_t> garbage = {0xAA, 0x03, 0x5A, 0x14, 0xBB, 0x00, 0xFF, 0x03, 0x03, 0x07, 0x02,
                                        0x10, 0x00, 0x00, 0xF9, 0x02, 0x83, 0x00, 0x03, 0x03, 0x00, 0x00,
                                        0x00, 0x2D, 0x84};

  std::vector<uint8_t> prefixed = garbage;
  prefixed.insert(prefixed.end(), clean.begin(), clean.end());
  Result r = run(prefixed);
  std::printf("resync (prefix): dropped=%u responses=%d/%d/%d\n", (unsigned) r.dropped, r.responses[2],
              r.responses[3], r.responses[4]);
  CHECK(r.dropped == garbage.size());
  for (uint8_t a : {2, 3, 4})
    CHECK(r.responses[a] == baseline.responses.at(a));
  CHECK(r.unpaired_responses == 0);
  CHECK(r.bad_start == 0);
  CHECK(r.bad_len == 0);
  CHECK(r.left_over == 0);

  // Garbage injected between polls in the middle of the stream, and a
  // corrupted response: only that one response may be lost.
  const size_t cut = line_offsets.at(5);
  std::vector<uint8_t> middle(clean.begin(), clean.begin() + cut);
  middle.insert(middle.end(), garbage.begin(), garbage.end());
  middle.insert(middle.end(), clean.begin() + cut, clean.end());
  CHECK(middle[line_offsets.at(2)] == 0x02);
  middle[line_offsets.at(2) + 40] ^= 0x01;  // inside the 3rd line's response (pack 2)
  r = run(middle);
  int total = r.responses[2] + r.responses[3] + r.responses[4];
  std::printf("resync (middle + corrupt): dropped=%u responses=%d\n", (unsigned) r.dropped, total);
  CHECK(total == 57 - 1);
  CHECK(r.responses[2] == 19);
  CHECK(r.unpaired_responses == 0);
  CHECK(r.bad_start == 0);
  CHECK(r.bad_len == 0);
  CHECK(r.left_over == 0);

  // Trailing partial frame is abandoned once the line goes idle.
  std::vector<uint8_t> trailing = clean;
  trailing.insert(trailing.end(), {0x02, 0x03, 0x5A, 0x14});
  r = run(trailing);
  CHECK(r.left_over == 0);
  CHECK(r.dropped == 4);
}

static void test_other_frames() {
  FrameSplitter s;
  RequestTracker t;
  // FC03 request then exception 02 (illegal data address) from slave 5.
  uint8_t req[8] = {0x05, 0x03, 0x00, 0x69, 0x00, 0x0B, 0, 0};
  uint16_t c = crc16_modbus(req, 6);
  req[6] = c & 0xFF;
  req[7] = c >> 8;
  uint8_t exc[5] = {0x05, 0x83, 0x02, 0, 0};
  c = crc16_modbus(exc, 3);
  exc[3] = c & 0xFF;
  exc[4] = c >> 8;
  // FC16 write request (2 registers) and its echo response, slave 6.
  uint8_t wreq[13] = {0x06, 0x10, 0x00, 0x10, 0x00, 0x02, 0x04, 0x12, 0x34, 0x56, 0x78, 0, 0};
  c = crc16_modbus(wreq, 11);
  wreq[11] = c & 0xFF;
  wreq[12] = c >> 8;
  uint8_t wresp[8] = {0x06, 0x10, 0x00, 0x10, 0x00, 0x02, 0, 0};
  c = crc16_modbus(wresp, 6);
  wresp[6] = c & 0xFF;
  wresp[7] = c >> 8;

  s.push(req, sizeof(req));
  s.push(exc, sizeof(exc));
  s.push(wreq, sizeof(wreq));
  s.push(wresp, sizeof(wresp));

  Frame f;
  uint16_t start = 0;
  CHECK(s.next(f) && f.type == FrameType::READ_REQUEST && f.start_register == 0x69 && f.quantity == 11);
  CHECK(!t.pair(f, &start));
  CHECK(s.next(f) && f.type == FrameType::EXCEPTION && f.payload_len == 1 && f.payload[0] == 0x02);
  CHECK(t.pair(f, &start) && start == 0x69);
  CHECK(s.next(f) && f.type == FrameType::WRITE_REQUEST && f.quantity == 2 && f.payload_len == 4);
  CHECK(!t.pair(f, &start));
  CHECK(s.next(f) && f.type == FrameType::WRITE_RESPONSE && f.start_register == 0x10);
  CHECK(t.pair(f, &start) && start == 0x10);
  CHECK(!s.next(f));
  CHECK(s.dropped_bytes() == 0);
}

// Modbus TCP: requests are wrapped in an MBAP header, and each reply comes
// back as exactly the RTU frame the bus carried (address, PDU, CRC).
static void test_mbap(const std::vector<uint8_t> &t13_stream) {
  // Request: pack 2, FC03 0x0000 x40, transaction 0x1234.
  uint8_t rtu_req[6] = {0x02, 0x03, 0x00, 0x00, 0x00, 0x28};
  uint8_t wrapped[12];
  CHECK(mbap_wrap(0x1234, rtu_req, 6, wrapped) == 12);
  const uint8_t want[12] = {0x12, 0x34, 0x00, 0x00, 0x00, 0x06, 0x02, 0x03, 0x00, 0x00, 0x00, 0x28};
  CHECK(std::memcmp(wrapped, want, 12) == 0);

  // Real replies from the T13 capture, as a gateway would send them.
  // Fed in small pieces, as the splitter's buffer is bounded.
  FrameSplitter split;
  std::vector<std::vector<uint8_t>> replies;
  Frame f;
  for (size_t pos = 0; pos < t13_stream.size(); pos += 32) {
    split.push(t13_stream.data() + pos, std::min<size_t>(32, t13_stream.size() - pos));
    while (split.next(f, false)) {
      if (f.type == FrameType::READ_RESPONSE)
        replies.emplace_back(f.raw, f.raw + f.raw_len);
    }
  }
  while (split.next(f, true)) {
    if (f.type == FrameType::READ_RESPONSE)
      replies.emplace_back(f.raw, f.raw + f.raw_len);
  }
  CHECK(replies.size() == 30);

  std::vector<uint8_t> tcp_stream = {0x00, 0x07, 0x99};  // junk first: must resync
  for (size_t i = 0; i < replies.size(); i++) {
    const auto &r = replies[i];
    const size_t pdu_and_unit = r.size() - 2;  // drop the CRC
    tcp_stream.push_back(i >> 8);
    tcp_stream.push_back(i & 0xFF);
    tcp_stream.push_back(0);
    tcp_stream.push_back(0);
    tcp_stream.push_back(pdu_and_unit >> 8);
    tcp_stream.push_back(pdu_and_unit & 0xFF);
    tcp_stream.insert(tcp_stream.end(), r.begin(), r.end() - 2);
  }
  // A gateway exception (0x0B, target did not answer) for pack 5.
  const uint8_t gw_exc[9] = {0x00, 0x99, 0x00, 0x00, 0x00, 0x03, 0x05, 0x83, 0x0B};
  tcp_stream.insert(tcp_stream.end(), gw_exc, gw_exc + 9);

  MbapSplitter m;
  size_t pos = 0, chunk = 1, got = 0;
  bool exception_seen = false;
  uint16_t tid;
  std::vector<uint8_t> rtu;
  while (pos < tcp_stream.size()) {
    const size_t n = std::min(chunk, tcp_stream.size() - pos);
    m.push(tcp_stream.data() + pos, n);
    pos += n;
    chunk = chunk % 37 + 1;  // uneven TCP segments
    while (m.next(&tid, rtu)) {
      if (got < replies.size()) {
        CHECK(tid == got);
        CHECK(rtu == replies[got]);  // byte for byte, CRC included
        got++;
      } else {
        CHECK(tid == 0x99);
        CHECK(rtu.size() == 5 && rtu[0] == 0x05 && rtu[1] == 0x83 && rtu[2] == 0x0B);
        CHECK(modbus_crc_ok(rtu.data(), rtu.size()));
        exception_seen = true;
      }
    }
  }
  CHECK(got == replies.size());
  CHECK(exception_seen);
  CHECK(m.dropped_bytes() == 3);
  CHECK(m.buffered() == 0);
  std::printf("mbap: %zu replies + 1 gateway exception rebuilt as RTU, %u junk bytes skipped\n", got,
              (unsigned) m.dropped_bytes());

  // A stream that never lines up stays bounded.
  MbapSplitter junk;
  for (int i = 0; i < 5000; i++) {
    const uint8_t b[4] = {0x00, 0x01, 0x00, 0x00};  // protocol 0, length runs off
    junk.push(b, 4);
    while (junk.next(&tid, rtu)) {
    }
    CHECK(junk.buffered() <= 2048 + 4);
  }
}

static void test_bounded() {
  FrameSplitter s(512);
  // A stream of a plausible-looking header byte pattern that never completes.
  for (int i = 0; i < 10000; i++) {
    s.push(static_cast<uint8_t>(i & 1 ? 0x03 : 0x01));
    Frame f;
    while (s.next(f)) {
    }
    CHECK(s.buffered() <= 512);
  }
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "eg4_link_frames.txt";
  size_t lines = 0;
  const std::vector<uint8_t> stream = load_capture(path, &lines);

  test_crc();
  test_capture(stream, lines);
  if (argc > 2) {
    size_t t13_lines = 0;
    const std::vector<uint8_t> t13 = load_capture(argv[2], &t13_lines);
    test_t13_capture(t13, t13_lines);
    test_mbap(t13);
  }
  test_t13_text();
  test_resync(stream);
  test_other_frames();
  test_bounded();

  if (failures) {
    std::printf("FAILED: %d check(s)\n", failures);
    return 1;
  }
  std::printf("All passive link tests passed\n");
  return 0;
}
