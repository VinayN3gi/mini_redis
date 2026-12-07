#include "server/client_handler.h"

#include "database/command_executor.h"
#include "protocol/resp_encoder.h"
#include "protocol/resp_parser.h"
#include "protocol/resp_types.h"

#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace miniredis::server {
namespace {

constexpr long kSocketPollMicroseconds = 100000;
constexpr auto kClientIdleTimeout = std::chrono::minutes{5};

bool ConvertCommand(const protocol::RespValue& value, protocol::Command& command,
                    std::string& error) {
    const auto* arguments = std::get_if<protocol::RespValue::Array>(&value.data);
    if (arguments == nullptr || arguments->empty()) {
        error = "ERR expected a non-empty array of bulk strings";
        return false;
    }

    command.reserve(arguments->size());
    for (const protocol::RespValue& argument : *arguments) {
        const auto* bulk_string =
            std::get_if<protocol::RespBulkString>(&argument.data);
        if (bulk_string == nullptr || !bulk_string->value.has_value()) {
            error = "ERR command arguments must be non-null bulk strings";
            return false;
        }
        command.push_back(*bulk_string->value);
    }
    return true;
}

}  // namespace

ClientHandler::ClientHandler(SOCKET client_socket, utils::Logger& logger,
                             database::Database& database,
                             const std::atomic_bool& shutdown_requested)
    : client_socket_(client_socket),
      logger_(logger),
      database_(database),
      shutdown_requested_(shutdown_requested) {}

ClientHandler::~ClientHandler() {
    if (client_socket_ != INVALID_SOCKET) {
        closesocket(client_socket_);
    }
}

void ClientHandler::Handle() {
    logger_.Info("Client connected.");
    std::array<char, 1024> buffer{};
    std::string pending_data;
    protocol::RESPParser parser;
    protocol::RESPEncoder encoder;
    database::CommandExecutor executor(database_);
    auto last_activity = std::chrono::steady_clock::now();

    while (!shutdown_requested_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() - last_activity >=
            kClientIdleTimeout) {
            logger_.Warning("Client idle timeout reached; closing connection.");
            return;
        }
        fd_set readable_sockets;
        FD_ZERO(&readable_sockets);
        FD_SET(client_socket_, &readable_sockets);
        timeval timeout{0, kSocketPollMicroseconds};

        const int ready = select(0, &readable_sockets, nullptr, nullptr, &timeout);
        if (ready == 0) {
            continue;
        }
        if (ready == SOCKET_ERROR) {
            logger_.Error("Client socket select failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return;
        }

        const int received =
            recv(client_socket_, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (received == 0) {
            logger_.Info("Client disconnected.");
            return;
        }
        if (received == SOCKET_ERROR) {
            logger_.Error("Client receive failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return;
        }

        last_activity = std::chrono::steady_clock::now();
        pending_data.append(buffer.data(), static_cast<std::size_t>(received));
        std::size_t processed = 0;
        while (processed < pending_data.size()) {
            const protocol::RespParseResult parse_result =
                parser.Parse(std::string_view(pending_data).substr(processed));
            if (parse_result.status == protocol::RespParseStatus::Incomplete) {
                break;
            }
            if (parse_result.status == protocol::RespParseStatus::Invalid) {
                logger_.Warning("Invalid RESP request: " + parse_result.error);
                const std::string response = encoder.Encode(protocol::RespValue{
                    protocol::RespError{"ERR Protocol error: " + parse_result.error}});
                SendAll(response.data(), response.size());
                return;
            }

            processed += parse_result.bytes_consumed;
            protocol::Command command;
            std::string command_error;
            protocol::RespValue response_value{
                protocol::RespError{"ERR invalid command"}};
            if (ConvertCommand(parse_result.value, command, command_error)) {
                logger_.Info("Received RESP command.");
                response_value = executor.Execute(command);
            } else {
                response_value.data =
                    protocol::RespError{std::move(command_error)};
            }

            const std::string response = encoder.Encode(response_value);
            if (!SendAll(response.data(), response.size())) {
                return;
            }
        }

        if (processed > 0) {
            pending_data.erase(0, processed);
        }
    }
}

bool ClientHandler::SendAll(const char* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const std::size_t remaining = size - sent;
        const int chunk_size = remaining > 0x7fffffff
                                   ? 0x7fffffff
                                   : static_cast<int>(remaining);
        const int result = send(client_socket_, data + sent, chunk_size, 0);
        if (result == SOCKET_ERROR || result == 0) {
            logger_.Error("Client send failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return false;
        }
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

}  // namespace miniredis::server
