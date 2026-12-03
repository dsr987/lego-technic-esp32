#pragma once

#include <Arduino.h>
#include <ESPAsyncWebServer.h>

// WebSocket callback только принимает и ставит сообщения в ограниченную очередь.
void handleWsMessage(AsyncWebSocketClient *client, uint8_t *data, size_t len);

// Выполняет не более одной принятой команды из основного loop().
void processPendingWsMessages();

void onWsEvent(
  AsyncWebSocket *server,
  AsyncWebSocketClient *client,
  AwsEventType type,
  void *arg,
  uint8_t *data,
  size_t len
);