/*
 * Copyright © 2020 Canonical Ltd.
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

#include "xdg_decoration_unstable_v1.h"

#include "expect_protocol_error.h"
#include "generated/xdg-decoration-unstable-v1-client.h"
#include "in_process_server.h"
#include "xdg_shell_stable.h"
#include "version_specifier.h"
#include "gmock/gmock.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>

using testing::_;
using testing::AtLeast;
using testing::Eq;
using namespace wlcs;

class XdgDecorationV1Test : public StartedInProcessServer
{
public:
    Client a_client{the_server()};
    Surface a_surface{a_client};
    XdgSurfaceStable xdg_surface{a_client, a_surface};

    void initialize_surface(Surface& surface, XdgSurfaceStable& surface_role)
    {
        auto configure_count = std::make_shared<unsigned int>(0);
        ON_CALL(surface_role, configure).WillByDefault([&surface_role, configure_count](auto serial)
            {
                xdg_surface_ack_configure(surface_role, serial);
                ++*configure_count;
            });

        wl_surface_commit(surface);
        a_client.dispatch_until([configure_count] { return *configure_count > 0; });
        a_client.roundtrip();
    }

    void request_mode(ZxdgToplevelDecorationV1& decoration, std::optional<uint32_t> mode)
    {
        auto configured = std::make_shared<bool>(false);
        {
            testing::InSequence sequence;
            EXPECT_CALL(decoration, configure(_)).Times(AtLeast(1));
            EXPECT_CALL(xdg_surface, configure(_))
                .Times(AtLeast(1))
                .WillRepeatedly([this, configured](uint32_t serial)
                    {
                        xdg_surface_ack_configure(xdg_surface, serial);
                        *configured = true;
                    });
        }

        if (mode)
        {
            zxdg_toplevel_decoration_v1_set_mode(decoration, *mode);
        }
        else
        {
            zxdg_toplevel_decoration_v1_unset_mode(decoration);
        }
        a_client.dispatch_until([configured] { return *configured; });
        a_client.roundtrip();

        testing::Mock::VerifyAndClearExpectations(&decoration);
        testing::Mock::VerifyAndClearExpectations(&xdg_surface);
    }
};

TEST_F(XdgDecorationV1Test, happy_path)
{
    ZxdgDecorationManagerV1 manager{a_client};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};

    EXPECT_NO_THROW(initialize_surface(a_surface, xdg_surface));
}

TEST_F(XdgDecorationV1Test, duplicate_decorations_throw_already_constructed)
{
    ZxdgDecorationManagerV1 manager{a_client};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};
    ZxdgToplevelDecorationV1 duplicate_decoration{manager, xdg_toplevel};

    EXPECT_PROTOCOL_ERROR(
        { a_client.roundtrip(); },
        &zxdg_decoration_manager_v1_interface,
        ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED);
}

TEST_F(XdgDecorationV1Test, destroying_toplevel_before_decoration_throws_orphaned)
{
    ZxdgDecorationManagerV1 manager{a_client};
    auto* xdg_toplevel2 = new XdgToplevelStable{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, *xdg_toplevel2};
    delete xdg_toplevel2;

    EXPECT_PROTOCOL_ERROR(
        { a_client.roundtrip(); }, &zxdg_decoration_manager_v1_interface, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED);
}

TEST_F(XdgDecorationV1Test, set_mode_client_results_in_a_configure_event)
{
    ZxdgDecorationManagerV1 manager{a_client};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};

    initialize_surface(a_surface, xdg_surface);
    request_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

TEST_F(XdgDecorationV1Test, set_mode_server_results_in_a_configure_event)
{
    ZxdgDecorationManagerV1 manager{a_client};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};

    initialize_surface(a_surface, xdg_surface);
    request_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

TEST_F(XdgDecorationV1Test, unset_mode_results_in_a_configure_event)
{
    ZxdgDecorationManagerV1 manager{a_client};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};

    initialize_surface(a_surface, xdg_surface);
    request_mode(decoration, std::nullopt);
}

TEST_F(XdgDecorationV1Test, version_1_rejects_decoration_after_buffer_commit)
{
    ZxdgDecorationManagerV1 manager{a_client, ExactlyVersion{1}};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    initialize_surface(a_surface, xdg_surface);
    a_surface.attach_buffer(100, 100);
    wl_surface_commit(a_surface);
    a_client.roundtrip();

    EXPECT_PROTOCOL_ERROR(
        {
            ZxdgToplevelDecorationV1 decoration(manager, xdg_toplevel);
            a_client.roundtrip();
        },
        &zxdg_toplevel_decoration_v1_interface,
        ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER);
}

TEST_F(XdgDecorationV1Test, version_2_allows_decoration_after_buffer_commit)
{
    ZxdgDecorationManagerV1 manager{a_client, AtLeastVersion{2}};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    initialize_surface(a_surface, xdg_surface);
    a_surface.attach_buffer(100, 100);
    wl_surface_commit(a_surface);
    a_client.roundtrip();

    ZxdgToplevelDecorationV1 decoration{manager, xdg_toplevel};
    EXPECT_NO_THROW(a_client.roundtrip());
}

TEST_F(XdgDecorationV1Test, version_2_allows_recreating_decoration_without_intervening_commit)
{
    ZxdgDecorationManagerV1 manager{a_client, AtLeastVersion{2}};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    std::optional<ZxdgToplevelDecorationV1> decoration{std::in_place, manager, xdg_toplevel};
    initialize_surface(a_surface, xdg_surface);
    request_mode(*decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    a_surface.attach_buffer(100, 100);
    wl_surface_commit(a_surface);
    a_client.roundtrip();

    decoration.reset();
    decoration.emplace(manager, xdg_toplevel);
    EXPECT_NO_THROW(a_client.roundtrip());
}

TEST_F(XdgDecorationV1Test, version_2_allows_recreating_decoration_after_commit_without_decoration)
{
    ZxdgDecorationManagerV1 manager{a_client, AtLeastVersion{2}};
    XdgToplevelStable xdg_toplevel{xdg_surface};
    std::optional<ZxdgToplevelDecorationV1> decoration{std::in_place, manager, xdg_toplevel};
    initialize_surface(a_surface, xdg_surface);
    request_mode(*decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    a_surface.attach_buffer(100, 100);
    wl_surface_commit(a_surface);
    a_client.roundtrip();

    decoration.reset();
    wl_surface_commit(a_surface);
    a_client.roundtrip();

    decoration.emplace(manager, xdg_toplevel);
    EXPECT_NO_THROW(a_client.roundtrip());
}
