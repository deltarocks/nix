#include <gtest/gtest.h>

#include "nix/store/derivations.hh"
#include "nix/store/local-overlay-store.hh"
#include "nix/store/store-open.hh"
#include "nix/util/file-system.hh"

namespace nix {

TEST(LocalOverlayStore, constructConfig_rootQueryParam)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalOverlayStoreConfig config{
        "",
        {
            {
                "root",
                std::string{root},
            },
        },
    };

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalOverlayStore, constructConfig_rootPath)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalOverlayStoreConfig config{std::string{root}, {}};

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalOverlayStore, upperLayer_notOverridden)
{
    LocalOverlayStoreConfig config{"", {}};
    EXPECT_FALSE(config.upperLayer.isOverridden());
}

TEST(LocalOverlayStore, upperLayer_overridden)
{
#ifdef _WIN32
    constexpr std::string_view upper = "C:\\some\\upper";
#else
    constexpr std::string_view upper = "/some/upper";
#endif
    LocalOverlayStoreConfig config{
        "",
        {
            {"upper-layer", std::string{upper}},
        },
    };
    EXPECT_TRUE(config.upperLayer.isOverridden());
    EXPECT_EQ(config.upperLayer.get(), std::filesystem::path{upper});
}

#ifndef _WIN32

class LocalOverlayStoreGCTest : public ::testing::TestWithParam<bool>
{};

TEST_P(LocalOverlayStoreGCTest, deletedPathsAreNotRegisteredAgain)
{
    AutoDelete tmpDir{canonPath(createTempDir(), /*resolveSymlinks=*/true)};
    auto lowerRoot = tmpDir.path() / "lower", upperRoot = tmpDir.path() / "upper";
    auto upperLayer = upperRoot / "nix/store";
    auto reopen = [&]() {
        return make_ref<LocalOverlayStore>(make_ref<LocalOverlayStoreConfig>(
            upperRoot,
            StoreConfig::Params{
                {"lower-store", lowerRoot.string()},
                {"upper-layer", upperLayer.string()},
                {"check-mount", "false"},
            }));
    };

    auto writeChain = [](Store & store) {
        std::vector<StorePath> paths;
        for (int n = 0; n < 4; n++) {
            Derivation drv{
                .outputs = {{"out", DerivationOutput{DerivationOutput::Deferred{}}}},
                .platform = "x86_64-linux",
                .builder = "foo",
                .env = {{"out", ""}},
                .name = fmt("chain-%d", n),
            };
            if (n)
                drv.inputs.insert(SingleDerivedPath::Opaque{paths.back()});
            fillInOutputPaths(drv, store);
            paths.push_back(store.writeDerivation(drv));
            ValidPathInfo out{*drv.outputs.at("out").path(store, drv.name, "out"), {store, Hash::dummy}};
            out.deriver = paths.back();
            out.narSize = 1;
            auto & localStore = dynamic_cast<LocalStore &>(store);
            writeFile(localStore.toRealPath(out.path), "");
            localStore.registerValidPath(out);
            paths.push_back(out.path);
        }
        return paths;
    };

    auto paths = writeChain(*reopen());
    writeChain(*openStore(lowerRoot.string()));

    auto order = paths;
    if (GetParam())
        std::reverse(order.begin(), order.end());
    for (auto & path : order)
        std::filesystem::rename(upperLayer / path.to_string(), tmpDir.path() / path.to_string());
    for (auto & path : order)
        std::filesystem::rename(tmpDir.path() / path.to_string(), upperLayer / path.to_string());

    GCOptions options;
    GCResults results;
    ref<LocalStore>(reopen())->collectGarbage(options, results);

    EXPECT_EQ(results.paths.size(), paths.size());
    EXPECT_EQ(reopen()->queryAllValidPaths(), StorePathSet{});
    for (auto & path : paths)
        EXPECT_FALSE(pathExists(upperLayer / path.to_string()));
}

INSTANTIATE_TEST_SUITE_P(DirectoryOrder, LocalOverlayStoreGCTest, ::testing::Bool());

#endif

} // namespace nix
