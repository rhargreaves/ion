#include "http2_conn.h"

#include <spdlog/spdlog.h>

#include <format>

#include "access_log.h"
#include "hpack/header_block_decoder.h"
#include "http2_frame_reader.h"
#include "version.h"

#if ION_ENABLE_OTEL
#include <opentelemetry/trace/provider.h>
#endif

namespace ion {

static constexpr std::string_view CLIENT_PREFACE{"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"};

static constexpr uint8_t FRAME_TYPE_DATA = 0x00;
static constexpr uint8_t FRAME_TYPE_HEADERS = 0x01;
static constexpr uint8_t FRAME_TYPE_SETTINGS = 0x04;
static constexpr uint8_t FRAME_TYPE_GOAWAY = 0x07;
static constexpr uint8_t FRAME_TYPE_WINDOW_UPDATE = 0x08;

static constexpr uint8_t FLAG_END_HEADERS = 0x04;
static constexpr uint8_t FLAG_END_STREAM = 0x01;

static constexpr size_t MAX_READ_BUFFER_SIZE = 64 * 1024;
static constexpr size_t INITIAL_READ_BUFFER_SIZE = 16 * 1024;
static constexpr size_t INITIAL_WRITE_BUFFER_SIZE = 16 * 1024;
static constexpr size_t TEMP_READ_BUFFER_SIZE = 16 * 1024;

static constexpr size_t MAX_FRAME_SIZE = 16384;
static constexpr uint32_t MAX_CONCURRENT_STREAMS = 100;
static constexpr uint32_t INITIAL_WINDOW_SIZE = 64 * 1024;

static constexpr std::chrono::seconds IDLE_TIMEOUT{5};

Http2Connection::Http2Connection(std::unique_ptr<Transport> transport, const std::string& client_ip,
                                 const Router& router)
    : transport_(std::move(transport)), client_ip_(client_ip), router_(router) {
    read_buffer_.reserve(INITIAL_READ_BUFFER_SIZE);
    write_buffer_.reserve(INITIAL_WRITE_BUFFER_SIZE);
}

Http2WindowUpdate Http2Connection::process_window_update_payload(std::span<const uint8_t> payload) {
    return Http2WindowUpdate::parse(payload.subspan<0, Http2WindowUpdate::wire_size>());
}

void Http2Connection::write_frame_header(const Http2FrameHeader& header) {
    std::array<uint8_t, Http2FrameHeader::wire_size> header_bytes{};
    header.serialize(header_bytes);
    enqueue_write(header_bytes);
}

void Http2Connection::write_settings(const std::vector<Http2Setting>& settings) {
    const Http2FrameHeader header{
        .length = static_cast<uint32_t>(settings.size() * Http2Setting::wire_size),
        .type = FRAME_TYPE_SETTINGS,
        .flags = 0x00,
        .stream_id = 0};

    write_frame_header(header);

    for (const auto& setting : settings) {
        std::array<uint8_t, Http2Setting::wire_size> setting_bytes{};
        setting.serialize(setting_bytes);
        enqueue_write(setting_bytes);
    }
}

void Http2Connection::write_settings_ack() {
    const Http2FrameHeader header{
        .length = 0, .type = FRAME_TYPE_SETTINGS, .flags = 0x01, .stream_id = 0};
    write_frame_header(header);
}

void Http2Connection::write_headers_response(uint32_t stream_id,
                                             std::span<const uint8_t> headers_data, uint8_t flags) {
    const Http2FrameHeader header{.length = static_cast<uint32_t>(headers_data.size()),
                                  .type = FRAME_TYPE_HEADERS,
                                  .flags = flags,
                                  .stream_id = stream_id};

    write_frame_header(header);
    enqueue_write(headers_data);
}

void Http2Connection::write_data_response(uint32_t stream_id, const std::vector<uint8_t>& body) {
    size_t remaining_bytes = body.size();
    size_t start = 0;

    while (remaining_bytes != 0) {
        size_t chunk_size = std::min(remaining_bytes, MAX_FRAME_SIZE - 128);
        remaining_bytes -= chunk_size;

        const Http2FrameHeader frame_header{
            .length = static_cast<uint32_t>(chunk_size),
            .type = FRAME_TYPE_DATA,
            .flags = remaining_bytes == 0 ? FLAG_END_STREAM : static_cast<uint8_t>(0),
            .stream_id = stream_id};

        write_frame_header(frame_header);

        spdlog::trace("enqueuing data frame for write (size: {}, rem: {})", chunk_size,
                      remaining_bytes);

        enqueue_write(std::span(body.data() + start, chunk_size));

        start += chunk_size;
    }
}

void Http2Connection::write_goaway(uint32_t last_stream_id, ErrorCode error_code) {
    const Http2GoAwayPayload payload{.last_stream_id = last_stream_id,
                                     .error_code = static_cast<uint32_t>(error_code)};

    const Http2FrameHeader header{.length = Http2GoAwayPayload::wire_size,
                                  .type = FRAME_TYPE_GOAWAY,
                                  .flags = 0x00,
                                  .stream_id = 0};

    write_frame_header(header);

    std::array<uint8_t, Http2GoAwayPayload::wire_size> payload_bytes{};
    payload.serialize(payload_bytes);
    enqueue_write(payload_bytes);
}

void Http2Connection::write_settings() {
    const std::vector<Http2Setting> settings = {
        {SettingId::HeaderTableSize, static_cast<uint32_t>(decoder_dynamic_table_.max_size())},
        {SettingId::MaxConcurrentStreams, MAX_CONCURRENT_STREAMS},
        {SettingId::InitialWindowSize, INITIAL_WINDOW_SIZE},
        {SettingId::MaxFrameSize, MAX_FRAME_SIZE}};

    write_settings(settings);
    spdlog::debug("SETTINGS frame sent");
}

void Http2Connection::fill_read_buffer() {
    while (true) {
        if (read_buffer_.size() + TEMP_READ_BUFFER_SIZE >= MAX_READ_BUFFER_SIZE) {
            spdlog::debug("read buffer full");
            return;
        }

        std::array<uint8_t, TEMP_READ_BUFFER_SIZE> buffer;  // NOLINT(*-pro-type-member-init)
        const auto bytes_read_res = transport_->read(buffer);

        if (!bytes_read_res) {
            switch (bytes_read_res.error()) {
                case TransportError::WantReadOrWrite:
                    spdlog::trace("transport want read/write");
                    break;
                case TransportError::ConnectionClosed:
                    spdlog::debug("transport connection closed");
                    update_state(Http2ConnectionState::ClientClosed);
                    break;
                case TransportError::ProtocolError:
                    spdlog::error("transport protocol error");
                    update_state(Http2ConnectionState::ProtocolError);
                    break;
                case TransportError::WriteError:
                    spdlog::error("transport write error");
                    break;
                case TransportError::OtherError:
                    spdlog::error("transport other error (presumed non fatal)");
                    break;
            }
            return;
        }
        const auto bytes_read = *bytes_read_res;
        update_last_activity();
        read_buffer_.insert(read_buffer_.end(), buffer.begin(), buffer.begin() + bytes_read);
        spdlog::trace("read {} bytes, buffer size now {}", bytes_read, read_buffer_.size());
    }
}

void Http2Connection::discard_processed_buffer(size_t length) {
    read_buffer_.erase(read_buffer_.begin(), read_buffer_.begin() + length);
}

ReadPrefaceResult Http2Connection::read_preface() {
    if (read_buffer_.size() < CLIENT_PREFACE.length()) {
        spdlog::trace("not enough data for preface ({} < {})", read_buffer_.size(),
                      CLIENT_PREFACE.length());
        return ReadPrefaceResult::NotEnoughData;
    }
    std::span<const uint8_t, CLIENT_PREFACE.size()> preface_span{read_buffer_.data(),
                                                                 CLIENT_PREFACE.size()};
    const std::string_view received(reinterpret_cast<const char*>(preface_span.data()),
                                    preface_span.size());
    if (received != CLIENT_PREFACE) {
        spdlog::error("invalid HTTP/2 preface received");
        return ReadPrefaceResult::ProtocolError;
    }

    spdlog::info("valid HTTP/2 preface received");
    write_settings();
    update_state(Http2ConnectionState::AwaitingFrame);
    discard_processed_buffer(CLIENT_PREFACE.size());
    return ReadPrefaceResult::Success;
}

bool Http2Connection::try_read_frame() {
    if (read_buffer_.size() < Http2FrameHeader::wire_size) {
        spdlog::trace("not enough data for frame header ({} < {})", read_buffer_.size(),
                      Http2FrameHeader::wire_size);
        return false;
    }

    std::span<const uint8_t> buffer{read_buffer_};
    const auto header = Http2FrameHeader::parse(buffer.subspan<0, Http2FrameHeader::wire_size>());
    spdlog::debug("received frame header: type: {}, flag: {:#04x}, length: {}", header.type,
                  header.flags, header.length);
    if (header.length > MAX_FRAME_SIZE) {
        spdlog::warn("frame too big (sz: {}, max: {})", header.length, MAX_FRAME_SIZE);
        update_state(Http2ConnectionState::ProtocolError);
        return true;
    }

    const size_t total_frame_size = Http2FrameHeader::wire_size + header.length;
    if (read_buffer_.size() < total_frame_size) {
        spdlog::trace("not enough data for whole frame ({} < {})", read_buffer_.size(),
                      total_frame_size);
        return false;
    }

    Http2FrameReader frame{header, buffer.subspan(Http2FrameHeader::wire_size, header.length)};
    process_frame(frame);
    discard_processed_buffer(total_frame_size);
    return true;
}

void Http2Connection::process_settings(std::vector<Http2Setting> settings) {
    for (const auto& [id, value] : settings) {
        switch (id) {
            case SettingId::HeaderTableSize: {
                encoder_dynamic_table_.set_max_table_size(value);
            } break;
            default: {
                spdlog::debug("unsupported setting: 0x{:x}: {}", std::to_underlying(id), value);
            } break;
        }
    }
}

void Http2Connection::process_frame(const Http2FrameReader& frame) {
    switch (frame.type()) {
        case FRAME_TYPE_SETTINGS: {
            spdlog::debug("received SETTINGS frame (stream={} flags={})", frame.stream_id(),
                          frame.flags());
            if (frame.has_flag(0x01)) {
                spdlog::debug("received SETTINGS ACK");
            } else {
                const auto settings = frame.read_settings();
                if (!settings) {
                    update_state(Http2ConnectionState::ProtocolError);
                    return;
                }
                process_settings(*settings);
                spdlog::debug("read {} settings, sending ACK", settings->size());
                write_settings_ack();
            }
            break;
        }
        case FRAME_TYPE_HEADERS: {
#if ION_ENABLE_OTEL
            auto tracer = opentelemetry::trace::Provider::GetTracerProvider()->GetTracer("ion");
            auto span = tracer->StartSpan("http_request");
            auto scope = tracer->WithActiveSpan(span);
#else
            SpanPtr span = nullptr;
#endif

            spdlog::debug("received HEADERS frame for stream {}", frame.stream_id());
            spdlog::debug(" - end headers: {}, end stream: {}, length: {}", frame.is_end_headers(),
                          frame.is_end_stream(), frame.length());

            log_dynamic_tables();
            auto hdrs = decoder_.decode(frame.headers_block());
            if (!hdrs) {
                update_state(Http2ConnectionState::ProtocolError);
                return;
            }

            for (const auto& hdr : *hdrs) {
                spdlog::debug(" - request header: {}: {}", hdr.name, hdr.value);
            }

            auto resp = process_request(*hdrs, span);
            auto hdrs_bytes = encoder_.encode(resp.headers);
            log_dynamic_tables();

            auto ending_stream = resp.body.empty();
            write_headers_response(frame.stream_id(), hdrs_bytes,
                                   FLAG_END_HEADERS | (ending_stream ? FLAG_END_STREAM : 0));
            spdlog::info(std::format("{} status code sent w/headers", resp.status_code));

            if (!ending_stream) {
                spdlog::info("sending response body (length: {})", resp.body.size());
                write_data_response(frame.stream_id(), resp.body);
            }

            AccessLog::log_request(*hdrs, resp.status_code, resp.body.size(), client_ip_);
            break;
        }
        case FRAME_TYPE_WINDOW_UPDATE: {
            spdlog::debug("received WINDOW_UPDATE frame for stream {}", frame.stream_id());
            const auto [window_size_increment] = frame.read_window_update();
            spdlog::debug("window size increment = {}", window_size_increment);
            break;
        }
        case FRAME_TYPE_GOAWAY: {
            spdlog::debug("received GOAWAY frame (stream {})", frame.stream_id());
            update_state(Http2ConnectionState::ClientClosed);
            break;
        }
        default:
            spdlog::debug("received unknown frame type: {}", frame.type());
            break;
    }
}

constexpr std::string_view state_to_string(Http2ConnectionState state) {
    switch (state) {
        case Http2ConnectionState::AwaitingHandshake:
            return "AwaitingHandshake";
        case Http2ConnectionState::AwaitingPreface:
            return "AwaitingPreface";
        case Http2ConnectionState::AwaitingFrame:
            return "AwaitingFrame";
        case Http2ConnectionState::ProtocolError:
            return "ProtocolError";
        case Http2ConnectionState::ClientClosed:
            return "ClientClosed";
        case Http2ConnectionState::Closing:
            return "Closing";
    }
    return "Unknown";
}

Http2ProcessResult Http2Connection::process() {
    try {
        return internal_process();
    } catch (const std::exception& e) {
        spdlog::error("unhandled error processing connection: {}", e.what());
        update_state(Http2ConnectionState::ProtocolError);
        return Http2ProcessResult::DiscardConnection;
    }
}

std::optional<Http2ProcessResult> Http2Connection::handle_handshake() {
    if (auto handshake_result = transport_->handshake()) {
        update_last_activity();
        spdlog::trace("transport handshake complete");
        update_state(Http2ConnectionState::AwaitingPreface);
        return std::nullopt;
    } else {
        if (handshake_result.error() == TransportError::WantReadOrWrite) {
            spdlog::trace("handshake: want read/write");
            return Http2ProcessResult::WantRead;
        }
        if (handshake_result.error() == TransportError::ConnectionClosed) {
            spdlog::trace("handshake: connection closed");
            return Http2ProcessResult::DiscardConnection;
        }
        spdlog::trace("handshake: connection error");
        return Http2ProcessResult::DiscardConnection;
    }
}

Http2ProcessResult Http2Connection::internal_process() {
    while (true) {
        spdlog::trace("processing state: {}", state_to_string(state_));

        if (state_ == Http2ConnectionState::AwaitingHandshake) {
            if (const auto result = handle_handshake()) {
                return *result;
            }
        }

        flush_write_buffer();

        // if we still have data to send, we are blocked on writing
        if (!write_buffer_.empty()) {
            return Http2ProcessResult::WantWrite;
        }

        fill_read_buffer();

        switch (state_) {
            case Http2ConnectionState::AwaitingPreface: {
                switch (read_preface()) {
                    case ReadPrefaceResult::Success:
                        break;
                    case ReadPrefaceResult::NotEnoughData:
                        return Http2ProcessResult::WantRead;
                    case ReadPrefaceResult::ProtocolError:
                        return Http2ProcessResult::DiscardConnection;
                }
                [[fallthrough]];
            }
            case Http2ConnectionState::AwaitingFrame: {
                if (try_read_frame()) {
                    spdlog::debug("frame processed, continuing...");
                    break;
                }
                return Http2ProcessResult::WantRead;
            }
            case Http2ConnectionState::Closing: {
                spdlog::debug("in closing state, completing shutdown");
                transport_->graceful_shutdown();
                update_state(Http2ConnectionState::ClientClosed);
                return Http2ProcessResult::DiscardConnection;
            }
            case Http2ConnectionState::ProtocolError: {
                spdlog::error("protocol error. closing connection");
                close();
                return Http2ProcessResult::DiscardConnection;
            }
            case Http2ConnectionState::ClientClosed: {
                return Http2ProcessResult::DiscardConnection;
            }
            default: {
                throw std::runtime_error("invalid state");
            }
        }
    }
}

void Http2Connection::close() {
    if (state_ == Http2ConnectionState::Closing) {
        spdlog::error("attempting to close connection in closing state");
        return;
    }
    write_goaway(1, (state_ != Http2ConnectionState::ProtocolError) ? ErrorCode::no_error
                                                                    : ErrorCode::protocol_error);
    spdlog::debug("GOAWAY frame enqueued");
    update_state(Http2ConnectionState::Closing);
}

void Http2Connection::update_state(Http2ConnectionState new_state) {
    if (new_state != state_) {
        spdlog::debug("connection state changed from {} to {}", state_to_string(state_),
                      state_to_string(new_state));
        state_ = new_state;
    }
}

void Http2Connection::log_dynamic_tables() {
    spdlog::debug("decoder dynamic table:");
    decoder_dynamic_table_.log_contents();
    spdlog::debug("encoder dynamic table:");
    encoder_dynamic_table_.log_contents();
}

static std::optional<std::string> get_header(const std::vector<HttpHeader>& headers,
                                             const std::string& name) {
    const auto it = std::find_if(headers.begin(), headers.end(),
                                 [name](const HttpHeader& hdr) { return hdr.name == name; });
    if (it == headers.end()) {
        return std::nullopt;
    }
    return it->value;
}

HttpResponse Http2Connection::process_request(const std::vector<HttpHeader>& headers,
                                              SpanPtr span) {
    auto path = get_header(headers, ":path");
    auto method = get_header(headers, ":method");

    if (!path || !method) {
        spdlog::error("invalid request: missing path or method");
        return HttpResponse{.status_code = 400};
    }

    span->SetAttribute("http.method", *method);
    span->SetAttribute("http.target", *path);
    span->SetAttribute("ion.client_ip", client_ip_);

    auto handler = router_.get_handler(path.value(), method.value());
    HttpRequest req{.method = *method, .path = *path, .headers = headers};

    HttpResponse resp;
    try {
        resp = handler(req);
    } catch (const std::exception& e) {
        spdlog::error("error processing request: {}", e.what());
        resp = HttpResponse{.status_code = 500};
    }

    span->SetAttribute("http.status_code", resp.status_code);

    resp.headers.insert(resp.headers.begin(),
                        HttpHeader{":status", std::to_string(resp.status_code)});
    if (!resp.body.empty()) {
        resp.headers.push_back({"content-length", std::to_string(resp.body.size())});
    }
    resp.headers.push_back({"server", std::string{SERVER_HEADER}});
    resp.headers.push_back({"x-powered-by", std::string{SERVER_HEADER}});
    return resp;
}

void Http2Connection::enqueue_write(std::span<const uint8_t> data) {
    write_buffer_.insert(write_buffer_.end(), data.begin(), data.end());
}

void Http2Connection::flush_write_buffer() {
    if (write_buffer_.empty()) {
        return;
    }

    // try to write the entire pending buffer.
    // if transport_->write uses SSL_write, we must pass the same write_buffer_.data()
    // until it succeeds or we will error out with SSL_ERROR_SSL!
    auto result = transport_->write(write_buffer_);
    if (!result) {
        if (result.error() == TransportError::WantReadOrWrite) {
            // do nothing. The buffer remains intact for the next attempt.
            // SSL_write requirement: address and size stay the same.
            spdlog::trace("transport busy, write will be resumed later");
        } else {
            spdlog::error("failed to flush write buffer: error: {}",
                          static_cast<int>(result.error()));
            update_state(Http2ConnectionState::ProtocolError);
        }
        return;
    }
    update_last_activity();
    spdlog::trace("flushed {} bytes from write buffer", *result);

    // remove what was actually sent
    write_buffer_.erase(write_buffer_.begin(), write_buffer_.begin() + *result);
}

void Http2Connection::update_last_activity() {
    last_activity_ = std::chrono::steady_clock::now();
}

bool Http2Connection::has_timed_out() const {
    return (std::chrono::steady_clock::now() - last_activity_) > IDLE_TIMEOUT;
}

}  // namespace ion
