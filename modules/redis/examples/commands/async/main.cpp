#include <weave>
#include <cstdlib>

static weave::Task<void> example()
{
  auto db = co_await weave::redis::connect(std::getenv("REDIS_URL"));
  co_await db.set("weave:example:recipient", "Ada");
  auto recipient = co_await db.get("weave:example:recipient");
  if (recipient) {
    WEAVE_LOG_INFO("Recipient: {}", *recipient);
  }

  co_await db.disconnect();
}

int main()
{
  return weave::run_main(example());
}
