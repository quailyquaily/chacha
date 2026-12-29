#pragma once
#include "internal.h"
#include "yyjson.h"

int cc_emit(call *c, chacha_event event);
bool cc_save(const char **dst, const char *s, bool append);
const char *cc_string(yyjson_val *obj, const char *key);
chacha_choice *cc_choice(chacha_result *r, size_t index);
chacha_tool_call *cc_tool(call *c, chacha_choice *choice, size_t index);
int cc_anthropic(call *c, yyjson_val *obj);
int cc_response(call *c, yyjson_val *obj);

int cc_gemini(call *c, yyjson_val *obj);
int cc_cloudflare(call *c, yyjson_val *obj);
int cc_parse(call *c, buffer *b);
yyjson_mut_val *cc_tools(call *c, yyjson_mut_doc *doc, bool flat);
bool cc_image(yyjson_mut_doc *d,yyjson_mut_val *parts,const chacha_message *m,bool responses);
