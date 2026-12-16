#include "zeta/agent_framework/workspace.hpp"

#include <atomic>
#include <bit>
#include <fstream>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>

#include "zeta/runtime/json.hpp"
namespace zeta::agent_framework {
namespace {
namespace fs = std::filesystem;
constexpr std::string_view prefix = "workspace:///";
constexpr auto error = "WORKSPACE_ERROR";
// FIPS 180-4 SHA-256. Workspace filenames use the first 96 bits.
std::string digest(std::string bytes) {
  using Word = std::uint32_t;
  constexpr Word k[] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
      0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
      0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
      0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
      0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
      0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
      0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  Word h[] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  auto bits = static_cast<std::uint64_t>(bytes.size()) * 8;
  bytes.push_back(char(128));
  while (bytes.size() % 64 != 56) bytes.push_back(0);
  for (int i = 56; i >= 0; i -= 8) bytes.push_back(char(bits >> i));
  for (std::size_t pos = 0; pos < bytes.size(); pos += 64) {
    Word w[64] = {};
    for (int i = 0; i < 64; ++i)
      w[i / 4] = (w[i / 4] << 8) | static_cast<unsigned char>(bytes[pos + i]);
    for (int i = 16; i < 64; ++i) {
      auto x = w[i - 15], y = w[i - 2];
      w[i] = w[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
             w[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, last] = h;
    for (int i = 0; i < 64; ++i) {
      Word t = last + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
               ((e & f) ^ (~e & g)) + k[i] + w[i];
      Word u = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) +
               ((a & b) ^ (a & c) ^ (b & c));
      last = g;
      g = f;
      f = e;
      e = d + t;
      d = c;
      c = b;
      b = a;
      a = t + u;
    }
    Word state[] = {a, b, c, d, e, f, g, last};
    for (int i = 0; i < 8; ++i) h[i] += state[i];
  }
  std::ostringstream out;
  out << std::hex << std::setfill(char(48));
  for (int i = 0; i < 3; ++i) out << std::setw(8) << h[i];
  return out.str();
}
std::string sanitize(std::string_view label) {
  std::string safe;
  for (unsigned char c : label) {
    if ((c & 192) == 128) continue;
    if (c >= 240) safe += '_';
    safe += ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '-')
                ? char(c)
                : '_';
  }
  return safe.empty() ? "block" : safe;
}
std::string next_id() {
  static std::atomic_uint64_t sequence{};
  auto n = ++sequence;
  std::string id;
  while (n) {
    id.insert(id.begin(), "0123456789abcdefghijklmnopqrstuvwxyz"[n % 36]);
    n /= 36;
  }
  std::random_device entropy;
  std::ostringstream out;
  out << id << "-" << std::hex << std::setfill(char(48));
  for (int i = 0; i < 4; ++i) out << std::setw(8) << entropy();
  return out.str();
}
class Memory final : public WorkspaceStore {
  mutable std::mutex mu;
  std::map<std::string, Value> data;

 public:
  AgentStatus put(const std::string& uri, const Value& v) override {
    if (uri.empty()) return AgentStatus::failure(error, "invalid uri");
    std::lock_guard lock(mu);
    data[uri] = v;
    return AgentStatus::success();
  }
  WorkspaceRead get(const std::string& uri) const override {
    if (uri.empty()) return WorkspaceRead::failure(error, "invalid uri");
    std::lock_guard lock(mu);
    auto it = data.find(uri);
    if (it == data.end()) return WorkspaceRead::success(std::nullopt);
    return WorkspaceRead::success(it->second);
  }
};
class Files final : public WorkspaceStore {
  fs::path root;
  mutable std::mutex mu;
  fs::path path(const std::string& uri) const {
    auto raw = std::string_view(uri);
    if (raw.starts_with(prefix)) raw.remove_prefix(prefix.size());
    return root / (sanitize(raw).substr(0, 100) + "-" + digest(uri) + ".json");
  }

 public:
  explicit Files(fs::path dir) : root(std::move(dir)) {}
  AgentStatus put(const std::string& uri, const Value& data) override {
    if (uri.empty()) return AgentStatus::failure(error, "invalid uri");
    auto record =
        Value::object({{"format", Value::string("zeta-workspace-block")},
                       {"version", Value::i64(1)},
                       {"uri", Value::string(uri)},
                       {"data", data}});
    auto json = runtime::serialize_json(record);
    if (!json.ok()) return AgentStatus::failure(error, "invalid data");
    std::lock_guard lock(mu);
    std::ofstream out(path(uri), std::ios::binary);
    out << *json.text << char(10);
    out.close();
    if (!out) return AgentStatus::failure(error, "workspace write failed");
    return AgentStatus::success();
  }
  WorkspaceRead get(const std::string& uri) const override {
    if (uri.empty()) return WorkspaceRead::failure(error, "invalid uri");
    std::lock_guard lock(mu);
    auto file = path(uri);
    std::ifstream in(file, std::ios::binary);
    if (!in) {
      std::error_code ec;
      if (!fs::exists(file, ec) && !ec)
        return WorkspaceRead::success(std::nullopt);
      return WorkspaceRead::failure(error, "workspace read failed");
    }
    std::ostringstream bytes;
    bytes << in.rdbuf();
    auto parsed = runtime::parse_json(bytes.str());
    if (parsed.ok()) {
      auto& v = *parsed.value;
      auto f = v.find("format"), rev = v.find("version"), key = v.find("uri"),
           data = v.find("data");
      if (f && *f == Value::string("zeta-workspace-block") && rev &&
          rev->as_i64() == 1 && key && *key == Value::string(uri) && data)
        return WorkspaceRead::success(*data);
    }
    return WorkspaceRead::failure(error, "invalid workspace record");
  }
};
}  // namespace
Workspace create_memory_workspace_store() { return std::make_shared<Memory>(); }
AgentResult<Workspace> create_file_workspace_store(
    const std::filesystem::path& root) {
  std::error_code ec;
  if (!root.empty()) fs::create_directories(root, ec);
  if (ec || root.empty())
    return AgentResult<Workspace>::failure(error, "invalid workspace root");
  return AgentResult<Workspace>::success(std::make_shared<Files>(root));
}
AgentResult<Value> bound_output_bytes(const Value& value, ByteLimit limit) {
  using Result = AgentResult<Value>;
  if (!limit) return Result::success(value);
  if (auto a = value.as_array()) {
    Value::Array kept;
    std::size_t used = 2;
    for (auto& item : *a) {
      auto json = runtime::serialize_json(item);
      if (!json.ok()) return Result::failure(error, "invalid block");
      used += json.text->size() + !kept.empty();
      if (used > *limit) break;
      kept.push_back(item);
    }
    return Result::success(Value::array(std::move(kept)));
  }
  auto json = runtime::serialize_json(value);
  if (!json.ok()) return Result::failure(error, "invalid block");
  auto& text = *json.text;
  if (text.size() <= *limit) return Result::success(value);
  // Scalar clipping follows JSON text slicing in UTF-16 code units.
  // Keep whole code points because the wire encoding requires valid UTF-8.
  std::size_t n = 0, units = 0;
  while (n < text.size()) {
    auto c = static_cast<unsigned char>(text[n]);
    units += c >= 240 ? 2 : 1;
    if (units > *limit) break;
    n += c < 128 ? 1 : c < 224 ? 2 : c < 240 ? 3 : 4;
  }
  return Result::success(Value::string(text.substr(0, n)));
}
AgentResult<std::string> Offloader::offload(const Value& block,
                                            const std::string& label) const {
  using Result = AgentResult<std::string>;
  if (!store_) return Result::failure(error, "missing workspace");
  try {
    auto uri = std::string(prefix) + sanitize(label) + "-" + next_id();
    auto bounded = bound_output_bytes(block, limit_);
    if (!bounded.ok()) return Result::failure(error, bounded.error.message);
    auto status = store_->put(uri, *bounded.value);
    if (!status.ok())
      return Result::failure(status.error.code, status.error.message);
    return Result::success(uri);
  } catch (const std::exception& e) {
    return Result::failure(error, e.what());
  }
}
WorkspaceRead Offloader::retrieve(const std::string& uri,
                                  ByteLimit limit) const {
  if (!store_ || !uri.starts_with(prefix))
    return WorkspaceRead::failure(error, "expected workspace uri");
  try {
    auto data = store_->get(uri);
    if (!data.ok() || !*data.value) return data;
    auto bounded = bound_output_bytes(**data.value, limit ? limit : limit_);
    if (!bounded.ok())
      return WorkspaceRead::failure(error, bounded.error.message);
    return WorkspaceRead::success(std::move(bounded.value));
  } catch (const std::exception& e) {
    return WorkspaceRead::failure(error, e.what());
  }
}
}  // namespace zeta::agent_framework
