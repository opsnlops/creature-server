#pragma once

#include <spdlog/spdlog.h>

#include "server/config/Configuration.h"

namespace creatures {

class CommandLine {

  public:
    CommandLine() = default;
    ~CommandLine() = default;

    static std::shared_ptr<Configuration> parseCommandLine(int argc, char **argv);

    /**
     * Work out the log level before there is a logger to ask.
     *
     * main() has to build its logger before it can parse the command line that
     * says what level it should run at, so this scans argv for --log-level and
     * falls back to LOG_LEVEL and then to the built-in default. The same
     * chicken-and-egg as --config, solved the same way (issue #278).
     *
     * The config file is NOT consulted here -- it is read inside
     * parseCommandLine -- so a level set only in the config file takes effect a
     * few lines into parsing rather than at the very first one. An unrecognized
     * name quietly yields the default; parseCommandLine validates it properly
     * and exits with a message, which it can only do once there is a logger.
     */
    static spdlog::level::level_enum earlyLogLevel(int argc, char **argv);

  private:
    static void listSoundDevices();
    static void listNetworkDevices();
    /// Resolve a NIC name to its OS interface index. uint16_t to match what
    /// Configuration stores; an index too large to represent throws rather
    /// than being truncated into a valid-looking one (issue #238).
    static uint16_t getInterfaceIndex(const std::string &interfaceName);
    static std::string getVersion();
};

} // namespace creatures