// Run with test/run_target_test.py test/sendspin_identity.cpp.
// Use real Sendspin key generation, isolated storage and no network listener.
#define SendspinHub IdentityTestHub
#include "../src/sendspin/SendspinHub.cpp"
#undef SendspinHub

#include <filesystem>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using lva::sendspin::FilePersistenceProvider;

struct Offline : sendspin::SendspinNetworkProvider {
    bool is_network_ready() override { return false; }
};

struct TempDir {
    char path[64] = "/tmp/lva-identity-XXXXXX";
    TempDir() {
        if (!::mkdtemp(path)) throw std::runtime_error("mkdtemp");
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

std::string Start(const fs::path& dir) {
    FilePersistenceProvider store(dir / "state", (dir / "config.json").c_str());
    Offline offline;
    sendspin::SendspinClientConfig cfg;
    cfg.name = "test";
    sendspin::SendspinClient client(std::move(cfg));
    client.set_network_provider(&offline);
    client.set_persistence_provider(&store);
    if (!client.start()) throw std::runtime_error("client start");
    auto id = client.client_id();
    client.stop();
    return store.is_network_ready() ? id : std::string{};
}
}  // namespace

int main() {
    TempDir tmp;
    const fs::path dir(tmp.path);
    const auto key = dir / "state/keypair";
    auto first = Start(dir);
    if (first.empty() || Start(dir) != first)
        throw std::runtime_error("identity did not survive restart");

    fs::rename(key, dir / "original");
    std::ofstream(key) << "bad";
    if (!Start(dir).empty() || fs::file_size(key) != 3)
        throw std::runtime_error("unreadable identity replaced or allowed online");
    fs::rename(dir / "original", key);
    if (Start(dir) != first) throw std::runtime_error("retry lost identity");

    fs::rename(dir / "state", dir / "previous");
    std::ofstream(dir / "state") << "not a directory";
    if (!Start(dir).empty()) throw std::runtime_error("ephemeral identity allowed online");
    fs::remove(dir / "state");
    const auto fresh = Start(dir);
    if (fresh.empty() || fresh == first || Start(dir) != fresh)
        throw std::runtime_error("new installation did not generate its own stable identity");
    std::puts("PASS restart, corrupt key, retry, unavailable storage and clean install");
}
