#include "transport/event_stream.h"

#include <stdexcept>
#include <vector>

#if defined(MINT_TEST_NO_HTTP) && __has_include("transport/http.h")
#error "The transport target exposed disabled HTTP support"
#endif
#if __has_include("core/cancellation.h")
#error "The transport target exposed core to event stream consumers"
#endif

int main() {
    const std::string wire =
        "\xef\xbb\xbf: keep-alive\r\n\r\n"
        "event: example\r\nid: 1\r\ndata: first\r\ndata:  你好 🌱\r\n\r\n"
        "data:second\n\n"
        "data\rdata: third\r\r"
        "data: incomplete\n";
    const std::vector<std::string> expected{"first\n 你好 🌱", "second", "\nthird"};
    // Split at every byte boundary, including inside UTF-8 and CRLF.
    // 在每一个字节边界切分，覆盖 UTF-8 字符和 CRLF 之间的断点。
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        std::vector<std::string> events;
        mint::EventStream stream([&](std::string_view data) { events.emplace_back(data); });
        stream.feed(std::string_view(wire).substr(0, split));
        stream.feed(std::string_view(wire).substr(split));
        if (events != expected) throw std::runtime_error("Incorrect SSE framing");
    }
}
