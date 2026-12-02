#include <nvecd/nvecdclient_c.h>
#include <string.h>

int main(void) {
  NvecdClientConfig_C config;
  NvecdClient_C* client;

  if (strcmp(nvecdclient_version(), NVECDCLIENT_VERSION_STRING) != 0) {
    return 2;
  }
  nvecdclient_config_init(&config);
  client = nvecdclient_create(&config);
  if (client == NULL) {
    return 1;
  }
  nvecdclient_destroy(client);
  return 0;
}
