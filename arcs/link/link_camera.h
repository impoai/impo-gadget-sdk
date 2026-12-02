#pragma once
#include "cJSON.h"
#include "noise_control.h"
cJSON *link_camera_invoke(const cJSON *params,const char *request_id,
                          noise_ctrl_session_generation_t generation);
