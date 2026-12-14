#include "TimeSeriesData.h"

// ZEPHCORE: ours. The first reading is kept at once (upstream waits until the
// clock passes interval_secs). Slots sit on a grid of interval_secs from it, and
// an interval that passed without a reading leaves its slot empty (NaN), so a
// gap or a forward clock jump (the first time sync) does not move older readings
// in time; a jump longer than the ring empties it.
void TimeSeriesData::recordData(mesh::RTCClock* clock, float value) {
  uint32_t now = clock->getCurrentTime();
  uint32_t steps;
  if (last_timestamp == 0) {
    steps = 1;
    last_timestamp = now;
  } else if (now >= last_timestamp + interval_secs) {
    steps = (now - last_timestamp) / interval_secs;
    last_timestamp += steps * interval_secs;
  } else {
    return;   // this interval has its reading
  }
  for (uint32_t k = 1; k < steps && k <= (uint32_t)num_slots; k++) {
    data[next] = NAN;
    next = (next + 1) % num_slots;
  }
  data[next] = value;   // append to cycle table
  next = (next + 1) % num_slots;
}

void TimeSeriesData::calcMinMaxAvg(mesh::RTCClock* clock, uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg* dest, uint8_t channel, uint8_t lpp_type) const {
  int i = next, n = num_slots;
  uint32_t ago = clock->getCurrentTime() - last_timestamp;
  int num_values = 0;
  float total = 0.0f;

  dest->_channel = channel;
  dest->_lpp_type = lpp_type;

  // start at most recet recording, back-track through to oldest
  while (n > 0) {
    n--;
    i = (i + num_slots - 1) % num_slots;  // go back by one
    if (ago >= end_secs_ago && ago < start_secs_ago && !isnan(data[i])) {   // filter by the desired time range  // ZEPHCORE: skip empty slots
      float v = data[i];
      num_values++;
      total += v;
      if (num_values == 1) {
        dest->_max = dest->_min = v;
      } else {
        if (v < dest->_min) dest->_min = v;
        if (v > dest->_max) dest->_max = v;
      }
    }
    ago += interval_secs;
  }
  // calc average
  if (num_values > 0) {
    dest->_avg = total / num_values;
  } else {
    dest->_max = dest->_min = dest->_avg = NAN;
  }
}
