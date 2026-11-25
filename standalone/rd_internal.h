#ifndef SCOUNDRILL_RD_INTERNAL_H
#define SCOUNDRILL_RD_INTERNAL_H

#include "scoundrill_rd.h"

#include <mutex>

// The returned lock serializes access even when validation fails.
std::unique_lock<std::mutex> lock_device(scoundrill_rd *device, scoundrill_rd_result &status);

// The caller holds the device lock.
bool editing_scene_active();
bool editing_frame_borrowed();
void close_editing_scene();

#endif
