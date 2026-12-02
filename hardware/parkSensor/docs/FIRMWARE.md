# Firmware do Estacionamento Inteligente (protótipo)

Documentação do firmware em [`main/main.c`](../main/main.c), escrito com a API do ESP-IDF (v6.1, alvo ESP32).

## 1. O que o firmware faz

Monitora **1 vaga** de estacionamento com **um sensor magnético**. Indica o estado da vaga com LEDs e **publica o estado via MQTT** (Wi-Fi) para o backend, que grava na tabela `vagas` e o entrega ao site por `GET /spots`.

| Estado da vaga | LED verde | LED vermelho |
|----------------|-----------|--------------|
| Livre          | aceso     | apagado      |
| Ocupada        | apagado   | aceso        |

O estado também é impresso no monitor serial a cada 500 ms. Os LEDs funcionam mesmo sem Wi-Fi ou broker.

```
ESP32 ──MQTT 1883 (Wi-Fi)──► Mosquitto ──► backend (FastAPI) ──► Postgres ──► site (GET /spots)
```

## 2. Hardware

Esquemático: [`assets/esquematico_esp32_gy82_vagas.svg`](../assets/esquematico_esp32_gy82_vagas.svg)

| Função                   | Pino ESP32 | Observação                          |
|--------------------------|------------|-------------------------------------|
| Sensor – SDA             | GPIO21     | I2C0. Pull-up interno habilitado    |
| Sensor – SCL             | GPIO22     | I2C0. Pull-up interno habilitado    |
| Vaga 1 – verde           | GPIO13     | Resistor de 220 Ω em série          |
| Vaga 1 – vermelho        | GPIO14     | Resistor de 220 Ω em série          |

O módulo usa o chip **HMC5883L** (magnetômetro de 3 eixos), alimentado em 3V3 e com GND comum com a placa.

### Bypass do MPU6050 (módulos GY-87/GY-82)

Nesses módulos o HMC5883L está no **barramento auxiliar do MPU6050** (`0x68`) e, ao ligar a placa, não responde no I2C principal. Antes de procurar o sensor, o firmware acorda o MPU6050 e liga o bypass:

| Registrador do MPU6050 | Valor | Significado |
|------------------------|-------|-------------|
| `0x6B` (PWR_MGMT_1)    | `0x00` | Sai do modo sleep |
| `0x6A` (USER_CTRL)     | `0x00` | I2C mestre do MPU desligado |
| `0x37` (INT_PIN_CFG)   | `0x02` | Bypass ligado |

Isso é refeito a cada tentativa de conexão, porque o MPU6050 perde a configuração quando fica sem energia. Em um módulo só com o HMC5883L (sem MPU6050), o passo é ignorado.

## 3. Como a detecção funciona

Um carro é uma grande massa de metal e **distorce o campo magnético** ao redor dele. O sensor mede o campo da vaga; se ele mudar o suficiente em relação ao normal, consideramos que há um carro.

1. **Referência:** quando o sensor é encontrado (no boot, ou depois, se for ligado com a placa já rodando), o firmware faz a média de `AMOSTRAS_REF` (20) leituras, ~1,5 s, e guarda X, Y e Z como "vaga livre". A referência é necessária porque o valor base varia de chip para chip.
2. **Comparação:** a cada 500 ms lê de novo e calcula a diferença para a referência.
3. **Decisão:** usa o módulo da diferença nos três eixos. Acima de `LIMITE_OCUPA` (0,040 Gauss) a leitura indica "ocupada"; uma vaga ocupada só volta a livre abaixo de `LIMITE_LIVRE` (0,025 Gauss).
4. **Debounce:** o estado da vaga só troca depois de `DEBOUNCE` (3) leituras seguidas discordando dele, ou seja, ~1,5 s. Isso evita LED piscando e rajadas de mensagens MQTT.

`campo_gauss` (enviado ao backend e mostrado no log) é esse módulo: `√(ΔX² + ΔY² + ΔZ²)`.

### Funcionamento sem sensor (máquina de estados)

O firmware **não depende do sensor**: dá para testar Wi-Fi, MQTT, backend e site com a placa sozinha. A vaga tem uma máquina de estados:

```
            sensor responde, configura e tira a referência
 SEM_SENSOR ─────────────────────────────────────────────▶ MEDINDO
     ▲                                                        │
     └─────────────── qualquer falha de I2C ──────────────────┘
```

| Estado | LEDs | Log | Publicado |
|--------|------|-----|-----------|
| `SEM_SENSOR` | apagados | `Vaga N: -` | `{"ocupada":null,"campo_gauss":null}` |
| `MEDINDO` | verde ou vermelho | `livre (0.012 G)` / `ocupada (0.214 G)` | `{"ocupada":false,...}` / `{"ocupada":true,...}` |

- Em `SEM_SENSOR`, o firmware tenta achar o sensor de novo a cada `BUSCA_MS` (5 s). Na primeira falha, o log lista os endereços que responderam no barramento (diagnóstico).
- Nenhuma leitura de I2C aborta o programa: uma falha durante a medição (fio solto, por exemplo) só leva a vaga para `SEM_SENSOR`.
- No backend, `ocupada: null` fica gravado como estado desconhecido, e o painel mostra a vaga como **"– SEM SENSOR"**.

## 4. Comunicação (Wi-Fi + MQTT)

### Tópicos

`<serial>` é o identificador da placa, que também é o seu usuário MQTT (ex.: `esp32-vagas-01`).

| Tópico | QoS | Retido | Payload | Quando |
|--------|-----|--------|---------|--------|
| `estacionamento/<serial>/vaga/1` | 1 | sim | `{"ocupada":true,"campo_gauss":0.142}`, ou `{"ocupada":null,"campo_gauss":null}` sem sensor | na mudança de estado, a cada 30 s (heartbeat) e ao (re)conectar |
| `estacionamento/<serial>/status` | 1 | sim | `online` / `offline` | `online` ao conectar; `offline` publicado pelo **broker** (Last Will) se a placa sumir |

- **Retido:** quem assina depois (por exemplo, o backend reiniciando) recebe na hora o último estado da vaga.
- **Heartbeat:** mesmo sem mudança, a vaga é reenviada a cada 30 s. No backend isso atualiza `ultima_leitura_em`, que indica se a placa está se comunicando.
- **Last Will:** configurado na conexão. Se a placa perder energia ou rede, o broker publica `offline` após ~1,5× o keepalive (30 s), ou seja, em até ~45 s.
- O broker só deixa cada placa publicar nos **próprios** tópicos (ACL em [`mosquitto/config/acl`](../../mosquitto/config/acl)).

### Credenciais

Ficam em `main/credentials.h`, que **não é versionado**. Copie o modelo e preencha:

```powershell
Copy-Item main\credentials.example.h main\credentials.h
```

| Constante | Exemplo | O que é |
|-----------|---------|---------|
| `WIFI_SSID`, `WIFI_SENHA` | `minha-rede` | Rede Wi-Fi **2,4 GHz** |
| `MQTT_URI` | `mqtt://192.168.0.10:1883` | IP do PC que roda o Mosquitto (`ipconfig`) |
| `MQTT_SERIAL` | `esp32-vagas-01` | Usuário MQTT da placa (cadastrado no broker) |
| `MQTT_SENHA` | — | Senha desse usuário |

Sem o arquivo, a compilação para com uma mensagem explicando o que fazer.

### Reconexão
- Wi-Fi: no evento `WIFI_EVENT_STA_DISCONNECTED` o firmware chama `esp_wifi_connect()` de novo.
- MQTT: o `esp-mqtt` reconecta sozinho. A cada `MQTT_EVENT_CONNECTED` a placa publica `online` e reenvia o estado da vaga.

## 5. Estrutura do código

O estado de cada vaga fica em um `vaga_t` (pinos, barramento e handle do sensor, estado da máquina, próxima busca, referência, ocupação, contador de debounce, último campo). O vetor `vagas[NUM_VAGAS]` (hoje com 1 vaga) é configurado no topo do arquivo, e todo o resto percorre esse vetor.

| Função | O que faz |
|--------|-----------|
| `barramento_inicia(vaga)` | Cria o barramento I2C e o handle do sensor (sem falar com ele, então funciona sem sensor). Estado inicial `SEM_SENSOR`. |
| `mpu_liga_bypass(vaga)` | Acorda o MPU6050 e liga o bypass, para o HMC5883L aparecer no barramento. |
| `sensor_conecta(vaga, n)` | `SEM_SENSOR` → `MEDINDO`: liga o bypass, procura o sensor (`i2c_master_probe`), escreve a configuração e tira a referência. |
| `barramento_varre(vaga, n)` | Diagnóstico: lista no log os endereços que respondem no barramento. |
| `vaga_atualiza(vaga, n, agora)` | Um passo da máquina de estados (busca ou leitura + decisão + debounce). Devolve se o que é publicado mudou. |
| `sensor_escreve(...)` / `sensor_le(...)` | Escreve um registrador / lê X, Z, Y e converte para Gauss (÷1090). Devolvem `esp_err_t`, nunca abortam. |
| `mostra_vaga(vaga)` | Verde (livre), vermelho (ocupada) ou apagado (sem sensor). |
| `wifi_inicia()` | NVS, `esp_netif`, loop de eventos, Wi-Fi station e handlers de reconexão. |
| `mqtt_inicia()` | Cria o cliente MQTT com usuário/senha e Last Will e o inicia. |
| `mqtt_evento()` | Trata conectado/desconectado. Ao conectar, publica `online` e pede o reenvio das vagas. |
| `publica_vaga(i)` | Publica o JSON da vaga `i` (retido, QoS 1); `ocupada:null` se estiver sem sensor. |
| `app_main()` | LEDs + barramento → Wi-Fi/MQTT → laço principal. |

Fluxo do `app_main`:

```
configura LEDs (apagados) e cria o barramento I2C
inicia Wi-Fi e MQTT (não bloqueiam)
loop a cada 500 ms:
    para cada vaga: vaga_atualiza()
        SEM_SENSOR: a cada 5 s tenta achar o sensor (e tira a referência)
        MEDINDO:    lê, decide, aplica debounce, atualiza LED;
                    falha de I2C -> SEM_SENSOR
    imprime no log ("-", "livre (...)" ou "ocupada (...)")
    se conectado: publica as vagas que mudaram
                  (ou todas, a cada 30 s ou logo após reconectar)
```

### Componentes do ESP-IDF usados

| Componente | Uso |
|-----------|-----|
| `esp_driver_gpio` | LEDs |
| `esp_driver_i2c` | `i2c_new_master_bus`, `i2c_master_bus_add_device`, `i2c_master_transmit(_receive)` |
| `esp_wifi`, `esp_netif`, `esp_event`, `nvs_flash` | Wi-Fi station |
| `esp_timer` | Relógio para o heartbeat |
| `espressif/mqtt` | Cliente MQTT (`mqtt_client.h`) |

> No ESP-IDF 6.x o MQTT **saiu do SDK** e virou componente gerenciado. Ele está declarado em [`main/idf_component.yml`](../main/idf_component.yml) e o `idf.py build` baixa sozinho para `managed_components/` (ignorado no git). O `dependencies.lock` gerado deve ser versionado, para todos usarem a mesma versão.

### Registradores do HMC5883L usados

Escritos no sensor:

| Registrador | Valor | Significado |
|-------------|-------|-------------|
| `0x00` (Config A) | `0x70` | Média de 8 amostras, 15 Hz |
| `0x01` (Config B) | `0x20` | Ganho ±1,3 Ga (1090 LSB/Ga) |
| `0x02` (Modo)     | `0x00` | Medição contínua |
| `0x03`–`0x08`     | —      | Dados: X(H,L), Z(H,L), Y(H,L) |

Atenção: a ordem dos dados no sensor é **X, Z, Y** (não X, Y, Z).

## 6. Como compilar e gravar

1. Crie `main/credentials.h` (seção 4).
2. Suba o broker e cadastre o usuário da placa (veja [`backend/api/README.md`](../../backend/api/README.md), seção MQTT).
3. No terminal do ESP-IDF, nesta pasta (`hardware/parkSensor`):

```bash
idf.py build
idf.py -p COMx flash monitor
```

(troque `COMx` pela porta serial da placa). Para sair do monitor: `Ctrl+]`.

No monitor, o esperado é ver `Wi-Fi conectado, IP ...` e depois `MQTT conectado`. Para conferir as mensagens chegando no broker:

```powershell
docker compose exec mosquitto mosquitto_sub -u plataforma -P <senha> -t "estacionamento/#" -v
```

## 7. Ajustes e testes

- **Ligue (ou conecte o sensor) com a vaga livre.** A referência é tirada quando o sensor é encontrado; se houver carro na vaga nesse momento, o resultado dela fica invertido.
- **`LIMITE_OCUPA` / `LIMITE_LIVRE`** (`main.c`): se a vaga acende vermelho sem carro, aumente; se não detecta o carro, diminua (mantendo o de liberar menor). Use os valores do log como guia.
- O limite ideal depende de como o sensor foi posicionado.
- **`DEBOUNCE`** e **`HEARTBEAT_MS`** também estão no topo do `main.c`.
- Se não conectar no broker: confira o IP em `MQTT_URI` e libere a porta 1883 no Firewall do Windows.
- **Diagnóstico do I2C:** o log mostra `sensor encontrado. Referencia ...`, ou, na primeira falha, os endereços que responderam no barramento. `nenhum dispositivo no I2C` indica fio/alimentação (3V3, GND, SDA/SCL trocados) ou simplesmente que não há sensor ligado. Um endereço `0x0D` indica um módulo com **QMC5883L** (outro chip, com outros registradores), que este firmware não suporta.

## 8. Limitações conhecidas (propositais, por ser protótipo)

- Limites baixos aumentam o alcance, mas também a sensibilidade a ruído e a objetos metálicos próximos.
- A referência não é salva; é recalculada a cada boot (ou quando o sensor reaparece).
- MQTT sem TLS (só para rede local). Credenciais gravadas no firmware.
- Sem buffer offline: mudanças ocorridas sem conexão não são enviadas uma a uma; ao reconectar vai só o estado atual.

## 9. Próximos passos sugeridos

1. Calibração salva na NVS (e um comando MQTT para recalibrar).
2. TLS na porta 8883 se o broker sair da rede local.
