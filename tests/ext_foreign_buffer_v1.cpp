/*
 * Copyright © Canonical Ltd.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 3,
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "expect_protocol_error.h"
#include "ext_foreign_buffer_v1.h"
#include "ext_foreign_toplevel_list_v1.h"
#include "ext_image_copy_capture_v1.h"
#include "geometry/size.h"
#include "helpers.h"
#include "in_process_server.h"
#include "version_specifier.h"
#include "xdg_shell_stable.h"
#include "generated/viewporter-client.h"

#include <gmock/gmock.h>

#include <sys/socket.h>

#include <chrono>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace testing;
using SizeEvent = wlcs::ExtForeignBufferSessionV1::SizeEvent;

namespace wlcs
{
WLCS_CREATE_INTERFACE_DESCRIPTOR(wp_viewporter)
WLCS_CREATE_INTERFACE_DESCRIPTOR(wp_viewport)
}

namespace
{
uint32_t constexpr red = 0xffff0000;
uint32_t constexpr blue = 0xff0000ff;
uint32_t constexpr white = 0xffffffff;

void fill(wlcs::ShmBuffer& buffer, uint32_t color)
{
    auto const data = buffer.data();
    for (size_t offset = 0; offset + sizeof(color) <= data.size(); offset += sizeof(color))
    {
        std::memcpy(data.data() + offset, &color, sizeof(color));
    }
}

void commit_buffer(wl_surface* surface, wl_buffer* buffer)
{
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(surface);
}

class Window
{
public:
    Window(wlcs::Client& client, std::string const& app_id)
        : client{client},
          surface{client},
          shell_surface{std::make_unique<NiceMock<wlcs::XdgSurfaceStable>>(client, surface)},
          toplevel{std::make_unique<NiceMock<wlcs::XdgToplevelStable>>(*shell_surface)}
    {
        ON_CALL(*shell_surface, configure(_)).WillByDefault([this](uint32_t serial)
            {
                xdg_surface_ack_configure(*shell_surface, serial);
                configured = true;
            });
        xdg_toplevel_set_app_id(*toplevel, app_id.c_str());
        wl_surface_commit(surface);
        client.dispatch_until([this] { return configured; });
    }

    Window(Window const&) = delete;
    Window& operator=(Window const&) = delete;

    void show(uint32_t color, int width = 100, int height = 100)
    {
        surface.attach_visible_buffer(new_buffer(color, width, height));
    }

    void show_pattern(std::function<uint32_t(int, int)> const& color_at, int width = 100, int height = 100)
    {
        auto& buffer = *buffers.emplace_back(std::make_unique<wlcs::ShmBuffer>(client, width, height));
        auto const data = buffer.data();
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                auto const color = color_at(x, y);
                std::memcpy(data.data() + (y * width + x) * sizeof(color), &color, sizeof(color));
            }
        }
        surface.attach_visible_buffer(buffer);
    }

    void commit_color(uint32_t color, int width = 100, int height = 100)
    {
        commit_buffer(surface, new_buffer(color, width, height));
        client.roundtrip();
    }

    void attach(wl_buffer* buffer)
    {
        commit_buffer(surface, buffer);
        client.roundtrip();
    }

    operator wl_surface*() const { return surface; }
    operator xdg_toplevel*() const { return *toplevel; }

    wlcs::Client& client;
    wlcs::Surface surface;

private:
    auto new_buffer(uint32_t color, int width, int height) -> wlcs::ShmBuffer&
    {
        auto& buffer = *buffers.emplace_back(std::make_unique<wlcs::ShmBuffer>(client, width, height));
        fill(buffer, color);
        return buffer;
    }

    std::unique_ptr<NiceMock<wlcs::XdgSurfaceStable>> const shell_surface;
    std::unique_ptr<NiceMock<wlcs::XdgToplevelStable>> const toplevel;
    std::vector<std::unique_ptr<wlcs::ShmBuffer>> buffers;
    bool configured{false};
};

struct CapturedFrame
{
    wlcs::Size size;
    std::vector<uint32_t> pixels;

    auto at(int x, int y) const -> uint32_t { return pixels[y * size.width.as_int() + x]; }
    auto centre() const -> uint32_t { return at(size.width.as_int() / 2, size.height.as_int() / 2); }
};

auto untransform(uint32_t transform, wlcs::Size buffer_size, std::vector<uint32_t> buffer) -> CapturedFrame
{
    if (transform == WL_OUTPUT_TRANSFORM_NORMAL)
    {
        return CapturedFrame{buffer_size, std::move(buffer)};
    }

    auto const buffer_width = buffer_size.width.as_int();
    auto const buffer_height = buffer_size.height.as_int();
    bool const swaps_axes = transform & WL_OUTPUT_TRANSFORM_90;
    auto const width = swaps_axes ? buffer_height : buffer_width;
    auto const height = swaps_axes ? buffer_width : buffer_height;

    CapturedFrame image{wlcs::Size{width, height}, std::vector<uint32_t>(buffer.size())};
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            auto const [bx, by] = [&]() -> std::pair<int, int>
                {
                    switch (transform)
                    {
                    case WL_OUTPUT_TRANSFORM_FLIPPED:     return {width - 1 - x, y};
                    case WL_OUTPUT_TRANSFORM_90:          return {y, width - 1 - x};
                    case WL_OUTPUT_TRANSFORM_FLIPPED_90:  return {y, x};
                    case WL_OUTPUT_TRANSFORM_180:         return {width - 1 - x, height - 1 - y};
                    case WL_OUTPUT_TRANSFORM_FLIPPED_180: return {x, height - 1 - y};
                    case WL_OUTPUT_TRANSFORM_270:         return {height - 1 - y, x};
                    case WL_OUTPUT_TRANSFORM_FLIPPED_270: return {height - 1 - y, width - 1 - x};
                    default:                              return {x, y};
                    }
                }();
            image.pixels[y * width + x] = buffer[by * buffer_width + bx];
        }
    }
    return image;
}

class Capture
{
public:
    Capture(wlcs::Client& client, wlcs::WlHandle<ext_image_capture_source_v1> source, ext_image_copy_capture_manager_v1* manager)
        : client{client},
          source{std::move(source)},
          session{ext_image_copy_capture_manager_v1_create_session(manager, this->source, 0)}
    {
        client.dispatch_until([this] { return session.buffer_size() && !session.is_dirty(); });
    }

    auto size() -> wlcs::Size
    {
        client.roundtrip();
        client.dispatch_until([this] { return session.buffer_size() && !session.is_dirty(); });
        return session.buffer_size().value();
    }

    auto next_frame(std::chrono::seconds timeout) -> std::optional<CapturedFrame>
    {
        for (int attempt = 0; attempt < 5; ++attempt)
        {
            if (!frame)
            {
                start_frame();
            }

            try
            {
                client.dispatch_until([this] { return frame->is_ready() || frame->failure_reason(); }, timeout);
            }
            catch (wlcs::Timeout const&)
            {
                return std::nullopt;
            }

            auto const reason = frame->failure_reason();
            if (!reason)
            {
                auto const transform = frame->transform();
                frame.reset();
                auto const data = target->data();
                std::vector<uint32_t> pixels(data.size() / sizeof(uint32_t));
                std::memcpy(pixels.data(), data.data(), data.size());
                return untransform(transform, target_size, std::move(pixels));
            }

            frame.reset();
            if (*reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS)
            {
                ADD_FAILURE() << "Capture failed with reason " << *reason;
                return std::nullopt;
            }

            client.dispatch_until([this] { return session.buffer_size() && !session.is_dirty(); });
        }

        ADD_FAILURE() << "Capture repeatedly failed buffer constraints";
        return std::nullopt;
    }

    auto wait_for(std::function<bool(CapturedFrame const&)> const& matches, std::string const& description) -> AssertionResult
    {
        auto const deadline = std::chrono::steady_clock::now() + wlcs::helpers::a_long_time();
        std::optional<CapturedFrame> last;
        while (std::chrono::steady_clock::now() < deadline)
        {
            auto const remaining = std::chrono::ceil<std::chrono::seconds>(deadline - std::chrono::steady_clock::now());
            if (auto image = next_frame(std::max(remaining, std::chrono::seconds{1})))
            {
                if (matches(*image))
                {
                    return AssertionSuccess();
                }

                last = std::move(image);
            }
        }

        auto failure = AssertionFailure() << "expected " << description << ", ";
        if (last)
        {
            failure << "last captured " << last->size << " with centre " << std::hex << last->centre();
        }
        else
        {
            failure << "no frame captured";
        }

        return failure;
    }

    auto wait_for_color(uint32_t color) -> AssertionResult
    {
        std::stringstream description;
        description << "color " << std::hex << color;
        return wait_for([color](CapturedFrame const& image) { return image.centre() == color; }, description.str());
    }

    auto shows_no_frame_or(uint32_t color) -> AssertionResult
    {
        auto const image = next_frame(wlcs::helpers::a_short_time());
        if (!image || image->centre() == color)
        {
            return AssertionSuccess();
        }
        return AssertionFailure() << "expected color " << std::hex << color << " or no frame, captured "
                                  << image->centre();
    }

private:
    void start_frame()
    {
        auto const size = session.buffer_size().value();
        if (!target || target_size != size)
        {
            target = std::make_unique<wlcs::ShmBuffer>(client, size.width.as_int(), size.height.as_int());
            target_size = size;
        }
        frame.emplace(ext_image_copy_capture_session_v1_create_frame(session));
        ext_image_copy_capture_frame_v1_attach_buffer(*frame, *target);
        ext_image_copy_capture_frame_v1_damage_buffer(*frame, 0, 0, size.width.as_int(), size.height.as_int());
        ext_image_copy_capture_frame_v1_capture(*frame);
    }

    wlcs::Client& client;
    wlcs::WlHandle<ext_image_capture_source_v1> const source;
    wlcs::ImageCopyCaptureSession session;
    std::unique_ptr<wlcs::ShmBuffer> target;
    wlcs::Size target_size;
    std::optional<wlcs::ImageCopyCaptureFrame> frame;
};

class ExtForeignBufferTest : public wlcs::StartedInProcessServer
{
public:
    wlcs::Client source_client{the_server()};
    wlcs::Client consumer{the_server()};
    wlcs::WlHandle<ext_foreign_buffer_manager_v1> manager{
        consumer.bind_if_supported<ext_foreign_buffer_manager_v1>(wlcs::AnyVersion)};
    wlcs::WlHandle<ext_foreign_toplevel_image_capture_source_manager_v1> toplevel_sources{
        consumer.bind_if_supported<ext_foreign_toplevel_image_capture_source_manager_v1>(wlcs::AnyVersion)};
    wlcs::WlHandle<ext_image_copy_capture_manager_v1> capture_manager{
        consumer.bind_if_supported<ext_image_copy_capture_manager_v1>(wlcs::AnyVersion)};
    wlcs::ExtForeignToplevelListV1 toplevel_list{consumer};
    std::list<wlcs::WlHandle<ext_image_capture_source_v1>> capture_sources;

    auto make_toplevel_source(std::string const& app_id, uint32_t color, int width = 100, int height = 100)
        -> std::unique_ptr<Window>
    {
        return make_toplevel_source(source_client, app_id, color, width, height);
    }

    auto make_toplevel_source(wlcs::Client& client, std::string const& app_id, uint32_t color, int width = 100, int height = 100)
        -> std::unique_ptr<Window>
    {
        auto window = std::make_unique<Window>(client, app_id);
        window->show(color, width, height);
        toplevel(app_id);
        return window;
    }

    /// The consumer's handle for the (mapped) toplevel with \p app_id
    auto toplevel(std::string const& app_id) -> wlcs::ExtForeignToplevelHandleV1 const&
    {
        consumer.dispatch_until([&]
            {
                for (auto const& handle : toplevel_list.toplevels())
                {
                    if (handle->app_id() == app_id && !handle->is_dirty() && !handle->closed())
                    {
                        return true;
                    }
                }
                return false;
            });
        for (auto const& handle : toplevel_list.toplevels())
        {
            if (handle->app_id() == app_id && !handle->closed())
            {
                return *handle;
            }
        }
        BOOST_THROW_EXCEPTION(std::runtime_error{"No toplevel with app ID " + app_id});
    }

    auto capture_source_for(std::string const& app_id) -> wlcs::WlHandle<ext_image_capture_source_v1>
    {
        return wlcs::wrap_wl_object(
            ext_foreign_toplevel_image_capture_source_manager_v1_create_source(toplevel_sources, toplevel(app_id)));
    }

    /// A foreign buffer session for \p app_id. The capture source is kept alive for the whole test.
    auto session_for(std::string const& app_id, ext_foreign_buffer_manager_v1* from = nullptr)
        -> std::unique_ptr<wlcs::ExtForeignBufferSessionV1>
    {
        auto const& source = capture_sources.emplace_back(capture_source_for(app_id));
        return std::make_unique<wlcs::ExtForeignBufferSessionV1>(
            ext_foreign_buffer_manager_v1_get_session(from ? from : static_cast<ext_foreign_buffer_manager_v1*>(manager), source));
    }

    /// Requests a buffer and waits for its size event
    auto buffer_for(wlcs::ExtForeignBufferSessionV1& session) -> wlcs::WlHandle<wl_buffer>
    {
        auto const sizes = session.sizes().size();
        auto buffer = session.get_buffer();
        session.dispatch_until_size(consumer, sizes + 1);
        return buffer;
    }

    auto capture_of(std::string const& app_id) -> std::unique_ptr<Capture>
    {
        return std::make_unique<Capture>(consumer, capture_source_for(app_id), capture_manager);
    }

    /// A window paired with a capture that automatically captures its latest contents
    auto make_window_capture_pair(std::string const& app_id = "consumer")
        -> std::pair<std::unique_ptr<Window>, std::unique_ptr<Capture>>
    {
        auto window = std::make_unique<Window>(consumer, app_id);
        window->show(blue);
        auto capture = capture_of(app_id);
        EXPECT_TRUE(capture->wait_for_color(blue));
        return {std::move(window), std::move(capture)};
    }

    /// The color shown by \p app_id, from a new capture session whose first frame is always complete
    auto current_color(std::string const& app_id) -> std::optional<uint32_t>
    {
        auto const image = capture_of(app_id)->next_frame(wlcs::helpers::a_long_time());
        return image ? std::optional{image->centre()} : std::nullopt;
    }

    /// Checks the server is still working, by mapping a new toplevel from a new client
    void expect_server_still_works()
    {
        wlcs::Client client{the_server()};
        auto const window = make_toplevel_source(client, "server-still-works", white);
        consumer.roundtrip();
    }
};
}

TEST_F(ExtForeignBufferTest, manager_can_be_bound)
{
    consumer.roundtrip();
}

TEST_F(ExtForeignBufferTest, manager_can_be_destroyed_without_sessions)
{
    {
        auto const second_manager = consumer.bind_if_supported<ext_foreign_buffer_manager_v1>(wlcs::AnyVersion);
    }
    consumer.roundtrip();
}

TEST_F(ExtForeignBufferTest, can_create_session_from_toplevel_source)
{
    auto const source = make_toplevel_source("source", red);
    auto const session = session_for("source");
    consumer.roundtrip();
    EXPECT_NE(session, nullptr);
}
