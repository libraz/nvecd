#include <nvecd/nvecdclient.h>
#include <nvecd/nvecdclient_c.h>

#include <cstring>

int main() {
  if (std::strcmp(nvecdclient_version(), NVECDCLIENT_VERSION_STRING) != 0) {
    return 2;
  }
  nvecd::client::ClientConfig config;
  config.host = "127.0.0.1";
  nvecd::client::NvecdClient client(config);
  return client.IsConnected() ? 1 : 0;
}
