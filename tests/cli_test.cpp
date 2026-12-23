// cli_test.cpp - the kc program over real processes: every command works on what
// earlier ones stored, and a failure is reported in the exit code.
// argv[1] is the kc program.
#include "test_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;

namespace {

std::string g_kc;
fs::path g_dir;

struct Run { int code = -1; std::string text; };

Run kc(const std::string& args, const std::string& input = "") {
  const fs::path out = g_dir / "out.txt";
  std::string cmd = "\"" + g_kc + "\" " + args + " > \"" + out.string() + "\" 2>&1";
  if (!input.empty()) cmd += " < \"" + input + "\"";
#ifdef _WIN32
  cmd = "\"" + cmd + "\"";   // cmd.exe drops the outer quotes
#endif
  Run r;
  r.code = std::system(cmd.c_str());
#ifndef _WIN32
  r.code = (r.code >> 8) & 0xff;
#endif
  std::ifstream f(out, std::ios::binary);
  r.text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return r;
}

bool has(const Run& r, const char* text) {
  if (r.text.find(text) != std::string::npos) return true;
  std::cerr << "exit " << r.code << ", expected '" << text << "' in: " << r.text << "\n";
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::cerr << "usage: kc_cli_test <kc program>\n"; return 2; }
  g_kc = argv[1];
  g_dir = fs::temp_directory_path() / ("kc_cli_" + std::to_string(kc_pid()));
  std::error_code ec;
  fs::remove_all(g_dir, ec);
  fs::create_directories(g_dir);
  const std::string root = (g_dir / "store").string();
#ifdef _WIN32
  CHECK_TRUE(_putenv_s("KC_ROOT", root.c_str()) == 0);
#else
  CHECK_TRUE(setenv("KC_ROOT", root.c_str(), 1) == 0);
#endif

  // An artifact of one process is found by the next one, and is not built again.
  CHECK_TRUE(has(kc("lookup vec_add 1024"), "miss"));
  Run built = kc("build vec_add 1024");
  CHECK_EQ(built.code, 0);
  CHECK_TRUE(has(built, "built id="));
  const std::string id = built.text.substr(built.text.find("id=") + 3, 32);
  Run found = kc("lookup vec_add 1024");
  CHECK_EQ(found.code, 0);
  CHECK_TRUE(has(found, id.c_str()));
  Run valid = kc("validate vec_add 1024");
  CHECK_EQ(valid.code, 0);
  CHECK_TRUE(has(valid, "valid=1"));

  // The kernel gets its arguments in the order it was built for: 1 + 2.
  Run exec = kc("execute vec_add 1024");
  CHECK_EQ(exec.code, 0);
  CHECK_TRUE(has(exec, "out0=3.00"));

  // Bad arguments and unknown artifacts are failures.
  CHECK_EQ(kc("build vec_add 0").code, 2);
  CHECK_EQ(kc("execute vec_add -5").code, 2);
  CHECK_EQ(kc("lookup vec_add 12x").code, 2);
  CHECK_EQ(kc("inspect 00000000000000000000000000000001").code, 1);
  CHECK_EQ(kc("evict 00000000000000000000000000000001").code, 1);
  CHECK_EQ(kc("nonsense").code, 2);

  // put stores a file that is this kernel, and refuses one that is not.
  fs::path blob;
  for (auto& e : fs::recursive_directory_iterator(root))
    if (e.path().extension() == ".blob") blob = e.path();
  CHECK_FALSE(blob.empty());
  const fs::path file = g_dir / "kernel.bin";
  fs::copy_file(blob, file);
  CHECK_EQ(kc("invalidate vec_add 1024").code, 0);
  CHECK_TRUE(has(kc("lookup vec_add 1024"), "miss"));
  { std::ofstream f(g_dir / "garbage.bin", std::ios::binary); f << "not a kernel"; }
  CHECK_EQ(kc("put vec_add 1024 \"" + (g_dir / "garbage.bin").string() + "\"").code, 1);
  CHECK_EQ(kc("put vec_add 1024 \"" + (g_dir / "missing.bin").string() + "\"").code, 1);
  CHECK_TRUE(has(kc("lookup vec_add 1024"), "miss"));
  CHECK_EQ(kc("put vec_add 1024 \"" + file.string() + "\"").code, 0);
  Run again = kc("execute vec_add 1024");
  CHECK_EQ(again.code, 0);
  CHECK_TRUE(has(again, "out0=3.00"));
  Run listed = kc("list");
  CHECK_EQ(listed.code, 0);
  CHECK_TRUE(has(listed, "op=vec_add"));
  CHECK_EQ(kc("put vec_add 2048 -", file.string()).code, 1);   // the bytes of another shape

  fs::remove_all(g_dir, ec);
  std::cout << "CLI_OK checks=" << kctest::g_checks << "\n";
  return 0;
}
