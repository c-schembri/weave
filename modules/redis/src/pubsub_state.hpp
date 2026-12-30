#pragma once

#include <weave/redis/connection.hpp>
#include <deque>
#include <set>
#include <variant>

namespace weave::redis::detail {

inline std::string_view subscription_command(SubscriptionMode mode, bool remove)
{
  switch (mode) {
  case SubscriptionMode::channels:
    return remove ? "UNSUBSCRIBE" : "SUBSCRIBE";
  case SubscriptionMode::patterns:
    return remove ? "PUNSUBSCRIBE" : "PSUBSCRIBE";
  case SubscriptionMode::sharded:
    return remove ? "SUNSUBSCRIBE" : "SSUBSCRIBE";
  }
  return {};
}

inline std::string_view subscription_message(SubscriptionMode mode)
{
  switch (mode) {
  case SubscriptionMode::channels:
    return "message";
  case SubscriptionMode::patterns:
    return "pmessage";
  case SubscriptionMode::sharded:
    return "smessage";
  }
  return {};
}

inline std::string_view subscription_ack(SubscriptionMode mode, bool remove)
{
  switch (mode) {
  case SubscriptionMode::channels:
    return remove ? "unsubscribe" : "subscribe";
  case SubscriptionMode::patterns:
    return remove ? "punsubscribe" : "psubscribe";
  case SubscriptionMode::sharded:
    return remove ? "sunsubscribe" : "ssubscribe";
  }
  return {};
}

struct SubscriptionAck {
  bool remove;
  std::optional<std::string> name;
  i64 count;
};

using SubscriptionFrame = std::variant<Message, SubscriptionAck>;

struct Subscriptions {
  std::optional<SubscriptionMode> mode;
  std::set<std::string> names;
  std::size_t name_bytes = 0;

  struct Delivery {
    Message message;
    std::size_t bytes;
  };

  std::deque<Delivery> messages;
  std::size_t message_bytes = 0;

  Result<SubscriptionFrame> decode(Value value, Protocol protocol) const
  {
    const auto kind = protocol == Protocol::resp3 ? ValueKind::push : ValueKind::array;
    if (!mode || value.kind != kind || value.elements.empty() || value.elements[0].kind != ValueKind::bulk_string) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    auto &fields = value.elements;
    const auto &type = fields[0].text;
    const bool pattern = *mode == SubscriptionMode::patterns;
    if (type == subscription_message(*mode)) {
      const std::size_t width = pattern ? 4 : 3;
      if (fields.size() != width) {
        return std::unexpected(make_error_code(ClientError::protocol));
      }
      for (std::size_t index = 1; index < fields.size(); ++index) {
        if (fields[index].kind != ValueKind::bulk_string) {
          return std::unexpected(make_error_code(ClientError::protocol));
        }
      }
      if (!names.contains(fields[1].text)) {
        return std::unexpected(make_error_code(ClientError::protocol));
      }

      Message message{std::move(fields[width - 2].text), std::move(fields[width - 1].text), std::nullopt};
      if (pattern) {
        message.pattern = std::move(fields[1].text);
      }

      return SubscriptionFrame{std::move(message)};
    }

    const bool adding = type == subscription_ack(*mode, false);
    const bool removing = type == subscription_ack(*mode, true);
    if ((!adding && !removing) || fields.size() != 3) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }
    if (fields[2].kind != ValueKind::integer || fields[2].integer < 0) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    SubscriptionAck ack{removing, std::nullopt, fields[2].integer};
    if (fields[1].kind == ValueKind::bulk_string) {
      ack.name = std::move(fields[1].text);
    } else if (fields[1].kind != ValueKind::null_bulk && fields[1].kind != ValueKind::null) {
      return std::unexpected(make_error_code(ClientError::protocol));
    }

    return SubscriptionFrame{std::move(ack)};
  }

  Result<void> enqueue(Message message, std::size_t bytes, const Options &options)
  {
    if (messages.size() >= options.max_pending_pushes || bytes > options.max_pending_push_bytes - message_bytes) {
      return std::unexpected(make_error_code(ClientError::resource_limit));
    }

    message_bytes += bytes;
    messages.push_back({std::move(message), bytes});

    return {};
  }

  Message pop()
  {
    auto delivery = std::move(messages.front());
    messages.pop_front();
    message_bytes -= delivery.bytes;

    return std::move(delivery.message);
  }
};

} // namespace weave::redis::detail
