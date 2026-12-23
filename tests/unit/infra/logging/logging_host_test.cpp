#include "logging/log.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <stdexcept>

int main() {
    const mint::test::EnvVar level("SPDLOG_LEVEL");
    const mint::test::EnvVar file("SPDLOG_FILE");
    namespace logging = mint::logging;
    const mint::test::TempDir dir("log-host");
    const auto previous = spdlog::default_logger();
    const auto host = std::make_shared<spdlog::logger>("mint");
    spdlog::register_logger(host);
    const auto check_host = [&] {
        if (spdlog::default_logger() != previous || spdlog::get("mint") != host)
            throw std::logic_error("Mint changed the host spdlog registry");
    };
    logging::InitializationOptions options;
    options.log_file_path = dir.path / "host.log";
    options.enable_stderr = false;
    {
        logging::Guard guard(options);
        check_host();
        logging::initialize(options);
        logging::set_level(logging::Level::Off);
        if (logging::should_log(logging::Level::Critical)) throw std::logic_error("Disabled logger remained active");
        check_host();
    }
    check_host();
    spdlog::drop("mint");
}
