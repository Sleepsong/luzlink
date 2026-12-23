// LuzLink plugin: tests that run by themselves in the game, without a second player. A partner made up by this file joins
// over the real network code (127.0.0.1), and what the game makes of it is measured. Started by the file
// mods\Luz\dev\selftest.txt (looked for every two seconds while no session runs, deleted when read); the results go to
// mods\Luz\dev\SelfTest.log. Each test is announced before it starts: after a crash the last line says which one it was.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace luzlink {

class Ghost;

class SelfTest {
public:
    explicit SelfTest(const std::wstring& home);
    ~SelfTest();
    void tick(Ghost& ghost);  // script fiber, after ghost.tick()
    bool running() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace luzlink
