#pragma once
#include <Arduino.h>
#include <EEPROM.h>

// Reserved EEPROM bytes 96..127. Existing project settings occupy the first
// part of EEPROM; do not move this record without checking the settings layout.
class RecoveryManager {
 public:
  enum State : uint8_t { IDLE = 0, MOVING_CLOSE = 1, MOVING_OPEN = 2,
                         INTERRUPTED = 3, COMPLETED_CLOSE = 4,
                         COMPLETED_OPEN = 5 };
  struct Record {
    uint32_t magic;
    uint8_t version;
    uint8_t state;
    uint8_t lastCompletedGroup;
    uint8_t reserved;
    uint32_t operationNumber;
    uint32_t plannedDurationMs;
    uint32_t checksum;
  };

  static constexpr int EEPROM_OFFSET = 96;
  static constexpr uint32_t MAGIC = 0x52435631UL;

  void begin() {
    EEPROM.get(EEPROM_OFFSET, record_);
    if (!valid(record_)) {
      memset(&record_, 0, sizeof(record_));
      record_.magic = MAGIC;
      record_.version = 1;
      record_.state = IDLE;
      save();
    } else if (record_.state == MOVING_CLOSE ||
               record_.state == MOVING_OPEN) {
      // The motor was moving when power disappeared. Never resume it.
      record_.state = INTERRUPTED;
      save();
    }
  }

  bool needsDecision() const { return record_.state == INTERRUPTED; }
  bool wasMovingClose() const { return record_.state == MOVING_CLOSE; }
  bool wasMovingOpen() const { return record_.state == MOVING_OPEN; }
  State state() const { return static_cast<State>(record_.state); }
  uint32_t operationNumber() const { return record_.operationNumber; }
  uint32_t plannedDurationMs() const { return record_.plannedDurationMs; }
  uint8_t lastCompletedGroup() const { return record_.lastCompletedGroup; }

  bool startClose(uint32_t durationMs) {
    return beginOperation(MOVING_CLOSE, durationMs);
  }
  bool startOpen(uint32_t durationMs) {
    return beginOperation(MOVING_OPEN, durationMs);
  }
  void completeClose() {
    record_.state = COMPLETED_CLOSE;
    record_.lastCompletedGroup = 1;
    record_.plannedDurationMs = 0;
    save();
  }
  void completeOpen() {
    record_.state = COMPLETED_OPEN;
    record_.lastCompletedGroup = 2;
    record_.plannedDurationMs = 0;
    save();
  }
  void stop() {
    record_.state = IDLE;
    record_.plannedDurationMs = 0;
    save();
  }
  void acknowledgeInterrupted() {
    if (record_.state == INTERRUPTED) {
      record_.state = IDLE;
      record_.plannedDurationMs = 0;
      save();
    }
  }
  const char* stateName() const {
    switch (record_.state) {
      case MOVING_CLOSE: return "MOVING_CLOSE";
      case MOVING_OPEN: return "MOVING_OPEN";
      case INTERRUPTED: return "INTERRUPTED";
      case COMPLETED_CLOSE: return "COMPLETED_CLOSE";
      case COMPLETED_OPEN: return "COMPLETED_OPEN";
      default: return "IDLE";
    }
  }

 private:
  Record record_{};

  bool beginOperation(uint8_t state, uint32_t durationMs) {
    record_.state = state;
    record_.plannedDurationMs = durationMs;
    ++record_.operationNumber;
    return save(); // Persist intent BEFORE the motor output is energized.
  }
  uint32_t checksum(const Record& r) const {
    return r.magic ^ (static_cast<uint32_t>(r.version) << 24) ^
           (static_cast<uint32_t>(r.state) << 16) ^
           (static_cast<uint32_t>(r.lastCompletedGroup) << 8) ^
           r.operationNumber ^ r.plannedDurationMs ^ 0xA53C91E7UL;
  }
  bool valid(const Record& r) const {
    return r.magic == MAGIC && r.version == 1 &&
           r.state <= COMPLETED_OPEN && r.checksum == checksum(r);
  }
  bool save() {
    record_.magic = MAGIC;
    record_.version = 1;
    record_.checksum = checksum(record_);
    EEPROM.put(EEPROM_OFFSET, record_);
    return EEPROM.commit();
  }
};
