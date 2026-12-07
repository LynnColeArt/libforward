#ifndef SCOUNDRILL_FORWARD_PROBE_H
#define SCOUNDRILL_FORWARD_PROBE_H

#include "scoundrill_rd.h"

scoundrill_rd_result draw_forward_probe(uint8_t *pixels);

scoundrill_rd_result draw_reference(const uint8_t *fixture, size_t length,
    uint8_t *baseline, uint8_t *edited, size_t capacity);

#endif
