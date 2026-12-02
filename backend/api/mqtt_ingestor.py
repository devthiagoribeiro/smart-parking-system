"""Ingestor MQTT: recebe o estado das vagas publicado pelas placas ESP32.

Fluxo: ESP32 -> Mosquitto -> (este módulo) -> tabela ``vagas`` -> GET /spots.
O navegador nunca fala MQTT; só o backend assina os tópicos.

Tópicos (``<app>`` = MQTT_APP, ``<serial>`` = usuário MQTT da placa):

    <app>/<serial>/vaga/<n>   JSON {"ocupada": bool, "campo_gauss": float}  retido
    <app>/<serial>/status     texto "online" | "offline" (Last Will)        retido

Só liga se ``MQTT_HOST`` estiver definido. Roda em uma thread do paho
(``loop_start``), que reconecta sozinha se o broker cair.
"""

import json
import logging
import os

import paho.mqtt.client as mqtt
from pydantic import ValidationError

from .database import SPOT_COUNT, set_device_status, touch_device, update_spot
from .schemas import SpotUpdate


log = logging.getLogger("mqtt_ingestor")
# O uvicorn só configura os próprios loggers; sem isto, os INFO daqui
# ("Conectado ao broker", "Placa X: online") não apareceriam no terminal.
if not log.handlers:
    _handler = logging.StreamHandler()
    _handler.setFormatter(logging.Formatter("%(levelname)s:     [mqtt] %(message)s"))
    log.addHandler(_handler)
    log.setLevel(logging.INFO)
    log.propagate = False

MQTT_HOST = os.getenv("MQTT_HOST")
MQTT_PORT = int(os.getenv("MQTT_PORT", "1883"))
MQTT_USER = os.getenv("MQTT_USER", "plataforma")
MQTT_PASSWORD = os.getenv("MQTT_PASSWORD")
MQTT_APP = os.getenv("MQTT_APP", "estacionamento")

_client = None


def handle_message(topic, payload, retained=False):
    """Trata uma mensagem. Devolve True se foi aceita.

    Separada do paho para poder ser testada sem broker.
    """
    parts = topic.split("/")
    if len(parts) < 3 or parts[0] != MQTT_APP:
        log.warning("Tópico fora do formato: %s", topic)
        return False
    serial, kind = parts[1], parts[2]

    if kind == "status" and len(parts) == 3:
        text = payload.decode("utf-8", "replace").strip().lower()
        if text not in ("online", "offline"):
            log.warning("Status inválido de %s: %r", serial, text)
            return False
        # "offline" vem do Last Will (publicado pelo broker): não é contato.
        set_device_status(serial, text == "online", touch_contact=text == "online")
        log.info("Placa %s: %s", serial, text)
        return True

    if kind == "vaga" and len(parts) == 4:
        try:
            spot_id = int(parts[3])
        except ValueError:
            spot_id = 0
        if not 1 <= spot_id <= SPOT_COUNT:
            log.warning("Vaga inexistente em %s", topic)
            return False
        try:
            data = SpotUpdate.model_validate(json.loads(payload))
        except (ValueError, ValidationError) as exc:
            log.warning("Payload inválido em %s: %s", topic, exc)
            return False

        update_spot(spot_id, data.ocupada, data.campo_gauss)
        # Mensagem retida entregue ao (re)assinar é estado antigo, não contato.
        if not retained:
            touch_device(serial)
        return True

    log.warning("Tipo de tópico desconhecido: %s", topic)
    return False


def _on_connect(client, userdata, flags, reason_code, properties):
    if reason_code.is_failure:
        log.error("Broker recusou a conexão: %s", reason_code)
        return
    log.info("Conectado ao broker %s:%s", MQTT_HOST, MQTT_PORT)
    client.subscribe(
        [(f"{MQTT_APP}/+/vaga/+", 1), (f"{MQTT_APP}/+/status", 1)]
    )


def _on_disconnect(client, userdata, flags, reason_code, properties):
    log.warning("Desconectado do broker (%s); tentando reconectar...", reason_code)


def _on_message(client, userdata, msg):
    # Uma mensagem com problema (ou o banco fora) não pode derrubar o ingestor.
    try:
        handle_message(msg.topic, msg.payload, retained=msg.retain)
    except Exception:
        log.exception("Erro ao tratar %s", msg.topic)


def start():
    """Inicia o ingestor em segundo plano (no-op sem MQTT_HOST)."""
    global _client
    if not MQTT_HOST:
        log.info("MQTT_HOST não definido: ingestor MQTT desligado.")
        return
    if _client is not None:
        return

    client = mqtt.Client(
        callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
        client_id="plataforma",
        clean_session=False,  # broker guarda QoS 1 enquanto o backend está fora
    )
    if MQTT_PASSWORD:
        client.username_pw_set(MQTT_USER, MQTT_PASSWORD)
    client.on_connect = _on_connect
    client.on_disconnect = _on_disconnect
    client.on_message = _on_message
    client.reconnect_delay_set(min_delay=1, max_delay=30)

    # connect_async + loop_start: não bloqueia o startup se o broker estiver
    # fora; o paho continua tentando em segundo plano.
    client.connect_async(MQTT_HOST, MQTT_PORT, keepalive=60)
    client.loop_start()
    _client = client


def stop():
    global _client
    if _client is not None:
        _client.disconnect()
        _client.loop_stop()
        _client = None
