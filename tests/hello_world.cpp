#include <string>
#include <iiWebServer.h>

#include <iostream>

static_assert(__cplusplus >= 202002L, "C++20 or newer is required");
int main()
{
    const std::string message = iiWebServer::helloWorld();
    std::cout << message << '\n';
    return message == std::string("Hello world!") ? 0 : 1;
}
