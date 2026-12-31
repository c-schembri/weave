#include <weave/main.hpp>
#include <weave/sync.hpp>
#include <weave/log.hpp>

static weave::Task<void> produce(weave::Channel<int> &channel)
{
  for (int value = 1; value <= 8; ++value) {
    co_await channel.send(value);
  }

  channel.close();
}

static weave::Task<void> consume(weave::Channel<int> &channel, int &total)
{
  while (auto value = co_await channel.receive()) {
    WEAVE_LOG_INFO("Received: %d", *value);
    total += *value;
  }
}

static weave::Task<int> pipeline()
{
  weave::Channel<int> channel(2);
  int total = 0;
  co_await weave::when_all(produce(channel), consume(channel, total));

  WEAVE_LOG_INFO("Total: %d", total);
  co_return total == 36 ? 0 : 1;
}

int main()
{
  return weave::run_main(pipeline());
}
