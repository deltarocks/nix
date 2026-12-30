#include <gtest/gtest.h>

#ifndef _WIN32

#  include <sys/socket.h>

#  include "nix/store/async-path-writer.hh"
#  include "nix/store/daemon.hh"
#  include "nix/store/derivation/aterm.hh"
#  include "nix/store/derivations.hh"
#  include "nix/store/globals.hh"
#  include "nix/store/local-store.hh"
#  include "nix/store/store-open.hh"
#  include "nix/util/file-system.hh"
#  include "nix/util/logging.hh"
#  include "nix/util/processes.hh"
#  include "nix/util/sync.hh"
#  include "nix/util/unix-domain-socket.hh"

namespace nix {

namespace {

struct RecordingLogger : Logger
{
    struct Act
    {
        Verbosity lvl;
        std::string name;
        std::string text;
        ActivityId parent;
        std::vector<std::pair<uint64_t, uint64_t>> progress;
        bool stopped = false;
    };

    struct State
    {
        std::map<ActivityId, Act> writing;
        size_t copyEvents = 0;
    };

    Sync<State> state_;

    void log(Verbosity lvl, std::string_view s) noexcept override {}

    void logEI(const ErrorInfo & ei) noexcept override {}

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        std::span<const Field> fields,
        ActivityId parent) noexcept override
    {
        if (type == actCopyPath || type == actCopyPaths)
            state_.lock()->copyEvents++;
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        std::string_view name,
        Metadata metadata,
        std::string_view s,
        ActivityId parent) noexcept override
    {
        if (name == "WritingDerivations")
            state_.lock()->writing.emplace(
                act, Act{.lvl = lvl, .name = std::string(name), .text = std::string(s), .parent = parent});
    }

    void stopActivity(ActivityId act) noexcept override
    {
        auto state(state_.lock());
        if (auto i = state->writing.find(act); i != state->writing.end())
            i->second.stopped = true;
    }

    void result(ActivityId act, ResultType type, std::span<const Field> fields) noexcept override
    {
        auto state(state_.lock());
        if (type == resSetExpected)
            state->copyEvents++;
        if (type != resProgress)
            return;
        if (auto i = state->writing.find(act); i != state->writing.end())
            i->second.progress.emplace_back(std::get<uint64_t>(fields[0]), std::get<uint64_t>(fields[1]));
    }
};

Derivation makeDrv(Store & store, std::string name, std::optional<StorePath> input)
{
    Derivation drv{
        .outputs = {{"out", DerivationOutput{DerivationOutput::Deferred{}}}},
        .platform = "x86_64-linux",
        .builder = "foo",
        .env = {{"out", ""}},
        .name = std::move(name),
    };
    if (input)
        drv.inputs.insert(SingleDerivedPath::Opaque{std::move(*input)});
    fillInOutputPaths(drv, store);
    return drv;
}

} // namespace

class AsyncPathWriterTest : public ::testing::Test
{
protected:
    static constexpr size_t count = 1200;

    AutoDelete tmpDir{canonPath(createTempDir(), /*resolveSymlinks=*/true)};
    RecordingLogger recorder;
    Logger * oldLogger = logger;
    bool oldFsync = settings.getLocalSettings().fsyncStorePaths;

    void SetUp() override
    {
        settings.getLocalSettings().fsyncStorePaths = true;
        logger = &recorder;
    }

    void TearDown() override
    {
        logger = oldLogger;
        settings.getLocalSettings().fsyncStorePaths = oldFsync;
    }

    ref<LocalStore> openLocal(std::string_view name)
    {
        return make_ref<LocalStore>(make_ref<LocalStoreConfig>(tmpDir.path() / name, StoreConfig::Params{}));
    }

    std::vector<StorePath> queueChain(Store & store, AsyncPathWriter & writer, std::vector<Derivation> & drvs)
    {
        std::vector<StorePath> paths;
        for (size_t n = 0; n < count; n++) {
            drvs.push_back(makeDrv(store, fmt("chain-%d", n), n ? std::optional{paths.back()} : std::nullopt));
            paths.push_back(store.writeDerivation(writer, drvs.back()));
        }
        return paths;
    }

    void
    checkSameAsOneByOne(LocalStore & store, const std::vector<StorePath> & paths, const std::vector<Derivation> & drvs)
    {
        auto expected = openLocal("one-by-one");
        ASSERT_EQ(paths.size(), drvs.size());
        for (size_t n = 0; n < paths.size(); n++) {
            auto path = static_cast<Store &>(*expected).writeDerivation(drvs[n]);
            ASSERT_EQ(path, paths[n]);
            auto want = *expected->queryPathInfo(path);
            auto got = *store.queryPathInfo(path);
            want.registrationTime = got.registrationTime = 0;
            ASSERT_EQ(got, want);
            ASSERT_EQ(readFile(store.toRealPath(path)), unparse(drvs[n], store));
            ASSERT_FALSE(pathExists(store.toRealPath(path).string() + ".unpacked"));
        }
    }

    void checkEvents(ActivityId parent)
    {
        auto state(recorder.state_.lock());
        EXPECT_EQ(state->copyEvents, 0u);
        ASSERT_EQ(state->writing.size(), 1u);
        auto & act = state->writing.begin()->second;
        EXPECT_EQ(act.lvl, lvlInfo);
        EXPECT_EQ(act.text, "");
        EXPECT_EQ(act.parent, parent);
        EXPECT_TRUE(act.stopped);
        ASSERT_GE(act.progress.size(), 2u);
        auto total = act.progress.front().second;
        EXPECT_GT(total, 0u);
        EXPECT_LE(total, count);
        EXPECT_EQ(act.progress.front().first, 0u);
        EXPECT_EQ(act.progress.back().first, total);
        for (size_t n = 1; n < act.progress.size(); n++) {
            EXPECT_GT(act.progress[n].first, act.progress[n - 1].first);
            EXPECT_EQ(act.progress[n].second, total);
        }
    }
};

TEST_F(AsyncPathWriterTest, batchIsSameAsOneByOne)
{
    auto store = openLocal("batched");
    auto writer = AsyncPathWriter::make(store);
    std::vector<Derivation> drvs;
    auto paths = queueChain(*store, *writer, drvs);
    {
        PushActivity pact(42);
        writer->waitForAllPaths();
    }
    checkEvents(42);
    writer->waitForAllPaths();
    writer->waitForPath(paths.back());
    checkEvents(42);
    checkSameAsOneByOne(*store, paths, drvs);
}

TEST_F(AsyncPathWriterTest, waitForPathReportsProgress)
{
    auto store = openLocal("batched");
    auto writer = AsyncPathWriter::make(store);
    std::vector<Derivation> drvs;
    auto paths = queueChain(*store, *writer, drvs);
    writer->waitForPath(paths.back());
    checkEvents(0);
    EXPECT_TRUE(store->isValidPath(paths.back()));
}

TEST_F(AsyncPathWriterTest, failedBatchRegistersNothing)
{
    auto store = openLocal("batched");
    auto writer = AsyncPathWriter::make(store);
    auto good = static_cast<Store &>(*store).writeDerivation(*writer, makeDrv(*store, "good", {}));
    writer->waitForAllPaths();

    auto bad = static_cast<Store &>(*store).writeDerivation(
        *writer, makeDrv(*store, "bad", StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-missing"}));
    EXPECT_THROW(writer->waitForPath(bad), InvalidPath);
    EXPECT_THROW(writer->waitForAllPaths(), InvalidPath);
    writer->waitForAllPaths();

    auto fresh = openLocal("batched");
    EXPECT_TRUE(fresh->isValidPath(good));
    EXPECT_FALSE(fresh->isValidPath(bad));
}

TEST_F(AsyncPathWriterTest, batchThroughDaemon)
{
    auto socketPath = tmpDir.path() / "socket";
    auto listener = createUnixDomainSocket(socketPath, 0600);

    Pid daemon = startProcess([&]() {
        auto store = openLocal("daemon");
        AutoCloseFD conn = accept(listener.get(), nullptr, nullptr);
        daemon::processConnection(
            store, FdSource(conn.get()), FdSink(conn.get()), NotTrusted, daemon::RecursiveFlag::NotRecursive);
        _exit(0);
    });

    std::vector<Derivation> drvs;
    std::vector<StorePath> paths;
    {
        auto store = openStore(fmt("unix://%s?max-connections=1", socketPath.string()));
        auto writer = AsyncPathWriter::make(store);
        paths = queueChain(*store, *writer, drvs);
        writer->waitForAllPaths();
        checkEvents(0);
        for (auto & path : paths)
            ASSERT_TRUE(store->isValidPath(path));
    }
    checkSameAsOneByOne(*openLocal("daemon"), paths, drvs);
}

TEST_F(AsyncPathWriterTest, daemonAcceptsDuplicatePaths)
{
    auto socketPath = tmpDir.path() / "socket";
    auto listener = createUnixDomainSocket(socketPath, 0600);

    Pid daemon = startProcess([&]() {
        auto store = openLocal("daemon");
        AutoCloseFD conn = accept(listener.get(), nullptr, nullptr);
        daemon::processConnection(
            store, FdSource(conn.get()), FdSink(conn.get()), NotTrusted, daemon::RecursiveFlag::NotRecursive);
        _exit(0);
    });

    auto source = openLocal("source");
    auto path = static_cast<Store &>(*source).writeDerivation(makeDrv(*source, "twice", {}));
    auto info = source->queryPathInfo(path);
    Store::PathsSource sources;
    for (int n = 0; n < 2; n++) {
        StringSink nar;
        source->narFromPath(path, nar);
        sources.emplace_back(*info, std::make_unique<StringSource>(std::move(nar.s)));
    }

    auto store = openStore(fmt("unix://%s?max-connections=1", socketPath.string()));
    Activity act(*logger, actUnknown);
    store->addMultipleToStore(std::move(sources), act);
    EXPECT_EQ(store->queryPathInfo(path)->narHash, info->narHash);
}

} // namespace nix

#endif
