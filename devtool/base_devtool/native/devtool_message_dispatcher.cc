// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "devtool/base_devtool/native/public/devtool_message_dispatcher.h"

#include <memory>
#include <utility>

#include "base/include/log/logging.h"
#include "devtool/base_devtool/native/public/cdp_domain_agent_base.h"
#include "devtool/base_devtool/native/public/message_sender.h"
#include "third_party/jsoncpp/include/json/reader.h"

namespace lynx {
namespace devtool {

namespace {

constexpr char kCDPMessageType[] = "CDP";

void SendInvalidRequest(const std::shared_ptr<MessageSender>& sender,
                        const Json::Value& message,
                        const std::string& error_message) {
  if (message.isObject() && message["id"].isInt64()) {
    sender->SendErrorResponse(message["id"].asInt64(),
                              CDPErrorCode::kInvalidRequest, error_message);
    return;
  }
  sender->SendErrorNotification(CDPErrorCode::kInvalidRequest, error_message);
}

bool ValidateCDPMessage(const std::shared_ptr<MessageSender>& sender,
                        const Json::Value& message) {
  if (!message.isObject()) {
    SendInvalidRequest(sender, message, "Message must be an object");
    return false;
  }
  if (!message.isMember("id") || !message["id"].isInt64()) {
    SendInvalidRequest(sender, message,
                       "Message must have integer 'id' property");
    return false;
  }
  if (!message.isMember("method") || !message["method"].isString() ||
      message["method"].asString().empty()) {
    SendInvalidRequest(sender, message,
                       "Message must have non-empty string 'method' property");
    return false;
  }
  if (message.isMember("params") && !message["params"].isNull() &&
      !message["params"].isObject()) {
    SendInvalidRequest(sender, message,
                       "Message 'params' property must be an object");
    return false;
  }
  if (message.isMember("sessionId") && !message["sessionId"].isString()) {
    SendInvalidRequest(sender, message,
                       "Message 'sessionId' property must be a string");
    return false;
  }
  for (const auto& property : message.getMemberNames()) {
    if (property != "id" && property != "method" && property != "params" &&
        property != "sessionId") {
      SendInvalidRequest(sender, message,
                         "Message has unknown property: " + property);
      return false;
    }
  }
  return true;
}

}  // namespace

void DevToolMessageDispatcher::DispatchMessage(
    const std::shared_ptr<MessageSender>& sender, const std::string& type,
    const std::string& msg) {
  Json::Value root;
  Json::Reader reader;
  if (!reader.parse(msg, root, false)) {
    if (type == kCDPMessageType) {
      sender->SendErrorNotification(CDPErrorCode::kParseError, "Invalid JSON");
    }
    return;
  }
  DispatchJsonMessage(sender, type, root);
}

void DevToolMessageDispatcher::DispatchCDPMessage(
    const std::shared_ptr<MessageSender>& sender, const Json::Value& msg) {
  if (!ValidateCDPMessage(sender, msg)) {
    return;
  }
  std::string method = msg["method"].asString();
  std::string domain = method.substr(0, method.find(kDomainDot));

  std::shared_lock<std::shared_mutex> lock(agent_mutex_);
  auto iter = agent_map_.find(domain);
  if (iter == agent_map_.end()) {
    sender->SendErrorResponse(msg["id"].asInt64(),
                              CDPErrorCode::kMethodNotFound,
                              "Not implemented: " + method);
  } else {
    iter->second->CallMethod(sender, msg);
  }
}

void DevToolMessageDispatcher::DispatchJsonMessage(
    const std::shared_ptr<MessageSender>& sender, const std::string& type,
    const Json::Value& msg) {
  if (type == kCDPMessageType) {
    DispatchCDPMessage(sender, msg);
    return;
  }
  std::shared_lock<std::shared_mutex> lock(handler_mutex_);
  auto it = handler_map_.find(type);
  if (it != handler_map_.end()) {
    it->second->handle(sender, type, msg);
    return;
  }
}

// TODO(zhoumingsong.smile): Add a task_runner for devtool, at now use
// DebugRouter Thread
void DevToolMessageDispatcher::RegisterMessageHandler(
    const std::string& type, std::unique_ptr<DevToolMessageHandler>&& handler) {
  std::unique_lock<std::shared_mutex> lock(handler_mutex_);
  auto it = handler_map_.find(type);
  if (it != handler_map_.end()) {
    LOGI("RegisterMessageHandler has exists:" << it->first);
  }
  handler_map_[type] = std::move(handler);
}

void DevToolMessageDispatcher::UnregisterMessageHandler(
    const std::string& type) {
  std::unique_lock<std::shared_mutex> lock(handler_mutex_);
  handler_map_.erase(type);
}

void DevToolMessageDispatcher::RegisterAgent(
    const std::string& agent_name,
    std::unique_ptr<CDPDomainAgentBase>&& agent) {
  std::unique_lock<std::shared_mutex> lock(agent_mutex_);
  agent_map_.emplace(agent_name, std::move(agent));
}

CDPDomainAgentBase* DevToolMessageDispatcher::GetAgent(
    const std::string& agent_name) {
  std::shared_lock<std::shared_mutex> lock(agent_mutex_);
  auto iter = agent_map_.find(agent_name);
  if (iter == agent_map_.end()) {
    return nullptr;
  } else {
    return iter->second.get();
  }
}

}  // namespace devtool
}  // namespace lynx
