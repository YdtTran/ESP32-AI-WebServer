#pragma once

class LocalWebServer {
public:
    static LocalWebServer& GetInstance();

    void Start();

private:
    LocalWebServer() = default;
    ~LocalWebServer() = default;
    LocalWebServer(const LocalWebServer&) = delete;
    LocalWebServer& operator=(const LocalWebServer&) = delete;

    bool started_ = false;
};
