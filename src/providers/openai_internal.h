#pragma once
#include "internal.h"
#include "yyjson.h"

int cc_emit(call *c, chacha_event event);
bool cc_save(const char **dst, const char *s, bool append);
const char *cc_string(yyjson_val *obj, const char *key);
chacha_choice *cc_choice(chacha_result *r, size_t index);
chacha_tool_call *cc_tool(call *c, chacha_choice *choice, size_t index);
int cc_response(call *c, yyjson_val *obj);
