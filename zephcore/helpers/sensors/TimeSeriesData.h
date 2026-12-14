#pragma once

#include <Arduino.h>
#include <mesh/Mesh.h>  // ZEPHCORE: our include path
#include <math.h>  // ZEPHCORE: NAN marks an empty slot

struct MinMaxAvg {
  float _min, _max, _avg;
  uint8_t _lpp_type, _channel;
};

class TimeSeriesData {
  float* data;
  int num_slots, next;
  uint32_t last_timestamp;
  uint32_t interval_secs;

public:
  // ZEPHCORE: an unconfigured series (no slots), so a table of them can be
  // declared and assigned once its configuration is known.
  TimeSeriesData() : data(nullptr), num_slots(0), next(0), last_timestamp(0), interval_secs(0) { }
  // ZEPHCORE: initializers in declaration order (-Wreorder).
  TimeSeriesData(float* array, int num, uint32_t secs) : data(array), num_slots(num), next(0), last_timestamp(0), interval_secs(secs) { 
    for (int i = 0; i < num; i++) data[i] = NAN;  // ZEPHCORE: empty slots, not readings of 0
  }
  TimeSeriesData(int num, uint32_t secs) : num_slots(num), next(0), last_timestamp(0), interval_secs(secs) {  // ZEPHCORE: order
    data = new float[num];
    for (int i = 0; i < num; i++) data[i] = NAN;  // ZEPHCORE: empty slots, not readings of 0
  }

  void recordData(mesh::RTCClock* clock, float value);
  void calcMinMaxAvg(mesh::RTCClock* clock, uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg* dest, uint8_t channel, uint8_t lpp_type) const;
};

