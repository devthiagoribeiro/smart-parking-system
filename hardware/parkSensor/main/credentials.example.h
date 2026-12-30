/*
 * Modelo de credenciais. Copie para "credentials.h" (mesma pasta) e preencha.
 * O credentials.h esta no .gitignore: NUNCA versione senhas reais.
 */
#pragma once

/* Rede Wi-Fi (2,4 GHz) */
#define WIFI_SSID   "Raimundo's Galaxy S21 FE 5G"
#define WIFI_SENHA  "SUA-SENHA"

/* Broker Mosquitto: IP do PC que roda o docker compose, na mesma rede */
#define MQTT_URI    "mqtt://192.168.0.10:1883"

/* Identificador da placa = usuario MQTT (cadastrado no mosquitto_passwd) */
#define MQTT_SERIAL "esp32-vagas-01"
#define MQTT_SENHA  "vaga"
