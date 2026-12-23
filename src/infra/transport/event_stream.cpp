#include "transport/event_stream.h"

namespace mint {

void EventStream::feed(std::string_view bytes) {
    while (!bytes.empty()) {
        if (after_cr_) {
            after_cr_ = false;
            if (bytes.front() == '\n') {
                bytes.remove_prefix(1);
                continue;
            }
        }
        const auto pos = bytes.find_first_of("\r\n");
        if (pos == bytes.npos) {
            line_ += bytes;
            return;
        }
        line_ += bytes.substr(0, pos);
        consume_line(line_);
        line_.clear();
        after_cr_ = bytes[pos] == '\r';
        bytes.remove_prefix(pos + 1);
    }
}

void EventStream::consume_line(std::string_view line) {
    if (first_line_ && line.starts_with("\xef\xbb\xbf")) line.remove_prefix(3);
    first_line_ = false;
    // Only a blank line commits an event. Join repeated data fields with LF.
    // 只有空行才能结束事件。多个 data 字段之间用换行符连接。
    if (line.empty()) {
        if (!data_.empty()) {
            data_.pop_back();
            handler_(data_);
        }
        data_.clear();
        return;
    }
    if (line != "data" && !line.starts_with("data:")) return;
    line.remove_prefix(line.size() == 4 ? 4 : 5);
    if (line.starts_with(' ')) line.remove_prefix(1);
    data_ += line;
    data_ += '\n';
}

} // namespace mint（命名空间结束）
