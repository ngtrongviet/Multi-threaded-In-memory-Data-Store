// RESP2 reply encoder: appends replies straight into a connection's output buffer, with no
// allocation per reply.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "util/buffer.h"

namespace coreshard::resp {

// "+OK\r\n", the most common reply, copied as a constant.
void write_ok(Buffer& out);

// "+<text>\r\n". A simple string is one line by definition: `text` must not contain CR or LF.
void write_simple(Buffer& out, std::string_view text);

// "-<message>\r\n". The message starts with an error code, as in "ERR unknown command 'foo'".
// Any CR or LF in it becomes a space, because error text can echo bytes a client sent.
void write_error(Buffer& out, std::string_view message);

// ":<n>\r\n".
void write_integer(Buffer& out, std::int64_t n);

// "$<length>\r\n<bytes>\r\n". Binary-safe: the length, not a terminator, says where the bytes end.
void write_bulk(Buffer& out, std::string_view bytes);

// "$-1\r\n": no value, as when GET finds no key.
void write_null_bulk(Buffer& out);

// "*<count>\r\n". The caller then writes exactly `count` elements.
void write_array_header(Buffer& out, std::size_t count);

// "*-1\r\n": a null array.
void write_null_array(Buffer& out);

}  // namespace coreshard::resp
