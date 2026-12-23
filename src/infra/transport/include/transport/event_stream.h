#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace mint {

// HTTP chunks can split a line, a CRLF pair, or a UTF-8 character.
// HTTP 数据块的边界可能落在一行、一个 CRLF 换行符或一个 UTF-8 字符中间。
class EventStream {
public:
    using Handler = std::function<void(std::string_view)>;

    explicit EventStream(Handler handler) : handler_(std::move(handler)) {}

    void feed(std::string_view bytes);

private:
    void consume_line(std::string_view line);

    Handler handler_;
    std::string line_;
    std::string data_;
    bool after_cr_ = false;
    bool first_line_ = true;
};

} // namespace mint（命名空间结束）
