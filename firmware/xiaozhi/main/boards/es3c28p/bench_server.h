#pragma once

class BenchServer {
public:
    static BenchServer& GetInstance();

    void Start();

private:
    BenchServer() = default;
    ~BenchServer() = default;
    BenchServer(const BenchServer&) = delete;
    BenchServer& operator=(const BenchServer&) = delete;

    bool started_ = false;
};
