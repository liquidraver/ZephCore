// app/RepeaterMesh.cpp: the neighbour table, with the real functions cut out at configure time.
#include "test.h"
#include <mesh/Identity.h>
#include <mesh/Utils.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#define MAX_NEIGHBOURS 3

namespace {

uint32_t uptime;
uint32_t k_uptime_seconds() { return uptime; }

template <typename T, typename Comparator>
void simple_sort(T* arr, int count, Comparator cmp) { std::stable_sort(arr, arr + count, cmp); }

struct NeighbourInfo {
    mesh::Identity id;
    uint32_t advert_timestamp = 0, heard_timestamp = 0;
    int8_t snr = 0;
    uint8_t side = 0;
};

struct RepeaterMesh {
    NeighbourInfo neighbours[MAX_NEIGHBOURS];
    uint8_t _side = 0;
    bool _tag_neighbour_side = false;

    void putNeighbour(const mesh::Identity &id, uint32_t timestamp, float snr);
    void formatNeighborsReply(char* reply);

    void hear(uint8_t who, uint32_t at) {
        mesh::Identity id;
        memset(id.pub_key, who, sizeof(id.pub_key));
        uptime = at;
        putNeighbour(id, 0, 1.0f);
    }
    std::string list(uint32_t at) {
        char reply[256];
        uptime = at;
        formatNeighborsReply(reply);
        return reply;
    }
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
#include "neighbours.inc"
#pragma GCC diagnostic pop

}  // namespace

TEST(neighbour_ages, "UNIT-NEIGHBOUR-001", "Neighbour ages count uptime, newest first, and the oldest entry makes room") {
    RepeaterMesh m;
    CHECK(m.list(5) == "-none-");
    m.hear(0x11, 10);
    m.hear(0x22, 20);
    m.hear(0x33, 30);
    CHECK(m.list(40) == "33333333:10:4\n22222222:20:4\n11111111:30:4");
    m.hear(0x11, 50);
    m.hear(0x44, 60);  // replaces 0x22, now the oldest
    CHECK(m.list(100) == "44444444:40:4\n11111111:50:4\n33333333:70:4");
}
