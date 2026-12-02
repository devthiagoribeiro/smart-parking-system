/*
 * Estacionamento inteligente (prototipo)
 * ESP32 + 1 modulo GY-87/GY-82 (HMC5883L atras do MPU6050) + 1 vaga
 * com LED verde/vermelho.
 * Publica o estado da vaga via MQTT (Wi-Fi) para o backend.
 * Funciona sem sensor: a vaga fica "sem sensor" (publica ocupada=null)
 * e o firmware tenta encontra-lo de novo periodicamente.
 * Pinagem: assets/esquematico_esp32_gy82_vagas.svg
 * Explicacao completa: docs/FIRMWARE.md
 */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "mqtt_client.h"

#if __has_include("credentials.h")
#include "credentials.h"
#else
#error "Crie main/credentials.h a partir de main/credentials.example.h (veja docs/FIRMWARE.md)"
#endif

static const char *TAG = "estacionamento";

/* LEDs */
#define VERDE1      GPIO_NUM_13
#define VERMELHO1   GPIO_NUM_14

/* I2C */
#define PIN_SDA1    GPIO_NUM_21
#define PIN_SCL1    GPIO_NUM_22

/* Sensor HMC5883L */
#define HMC_ADDR    0x1E
#define HMC_GANHO   1090.0f /* LSB/Gauss para o ganho +-1,3 Ga (Config B = 0x20) */
/* Sensibilidade: variacao do campo (Gauss) em relacao a referencia.
 * Quanto menor, maior a distancia de deteccao e mais sujeito a ruido. */
#define LIMITE_OCUPA    0.040f  /* acima disso: ocupada */
#define LIMITE_LIVRE    0.025f  /* ocupada so volta a livre abaixo disso */
#define AMOSTRAS_REF    20      /* leituras para a media da referencia */
#define I2C_TIMEOUT_MS  50

/* MPU6050 dos modulos GY-87/GY-82: o HMC5883L fica no barramento auxiliar
 * dele e so aparece no I2C principal com o bypass ligado */
#define MPU_ADDR            0x68
#define MPU_REG_INT_PIN_CFG 0x37
#define MPU_REG_USER_CTRL   0x6A
#define MPU_REG_PWR_MGMT_1  0x6B

/* Deteccao e envio */
#define PERIODO_MS      500     /* intervalo entre leituras */
#define DEBOUNCE        3       /* leituras seguidas para trocar o estado */
#define HEARTBEAT_MS    30000   /* reenvio periodico mesmo sem mudanca */
#define BUSCA_MS        5000    /* sem sensor: intervalo entre novas tentativas */

/* Topicos MQTT: estacionamento/<serial>/... */
#define MQTT_APP        "estacionamento"
#define TOPICO_STATUS   MQTT_APP "/" MQTT_SERIAL "/status"

#define NUM_VAGAS 1

/*
 * Maquina de estados de cada vaga:
 *
 *   SEM_SENSOR --(sensor responde, configura e tira referencia)--> MEDINDO
 *   MEDINDO    --(qualquer falha de I2C)--------------------------> SEM_SENSOR
 *
 * Em SEM_SENSOR os LEDs ficam apagados, a vaga e publicada como
 * ocupada=null ("-") e a busca e repetida a cada BUSCA_MS.
 */
typedef enum { SEM_SENSOR, MEDINDO } estado_t;

typedef struct {
    i2c_port_num_t porta;
    gpio_num_t sda, scl;
    gpio_num_t verde, vermelho;
    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t sensor;
    estado_t estado;
    int64_t proxima_busca;  /* ms: quando tentar achar o sensor de novo */
    bool avisado;           /* ja mostrou o diagnostico do barramento */
    float ref_x, ref_y, ref_z;  /* referencia (vaga livre) */
    bool ocupada;           /* estado confirmado (apos debounce) */
    int contagem;           /* leituras seguidas discordando do estado */
    float campo;            /* |variacao| do campo na ultima leitura (Gauss) */
} vaga_t;

static vaga_t vagas[NUM_VAGAS] = {
    { .porta = I2C_NUM_0, .sda = PIN_SDA1, .scl = PIN_SCL1, .verde = VERDE1, .vermelho = VERMELHO1 },
};

static esp_mqtt_client_handle_t mqtt;
static volatile bool mqtt_conectado = false;
static volatile bool publicar_tudo = false;   /* pedido apos (re)conectar */

static int64_t agora_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ------------------------------------------------------------------ */
/* Sensor (nenhuma funcao aborta: erros viram SEM_SENSOR)              */
/* ------------------------------------------------------------------ */

/* Escreve um valor em um registrador do sensor */
static esp_err_t sensor_escreve(i2c_master_dev_handle_t sensor, uint8_t reg, uint8_t valor)
{
    uint8_t dados[2] = { reg, valor };
    return i2c_master_transmit(sensor, dados, 2, I2C_TIMEOUT_MS);
}

/* Le o campo magnetico nos eixos X, Y e Z (em Gauss) */
static esp_err_t sensor_le(i2c_master_dev_handle_t sensor, float *x, float *y, float *z)
{
    uint8_t reg = 0x03;   /* primeiro registrador de dados */
    uint8_t d[6];         /* X(2 bytes) Z(2 bytes) Y(2 bytes) */
    esp_err_t err = i2c_master_transmit_receive(sensor, &reg, 1, d, 6, I2C_TIMEOUT_MS);
    if (err != ESP_OK) return err;

    *x = (int16_t)((d[0] << 8) | d[1]) / HMC_GANHO;
    *z = (int16_t)((d[2] << 8) | d[3]) / HMC_GANHO;
    *y = (int16_t)((d[4] << 8) | d[5]) / HMC_GANHO;
    return ESP_OK;
}

/* Lista no log todos os enderecos que respondem no barramento (diagnostico) */
static void barramento_varre(const vaga_t *v, int numero)
{
    char achados[128] = "";
    int n = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(v->bus, addr, 20) == ESP_OK) {
            size_t len = strlen(achados);
            snprintf(achados + len, sizeof achados - len, " 0x%02X", addr);
            n++;
        }
    }
    if (n == 0) {
        ESP_LOGW(TAG, "Vaga %d: nenhum dispositivo no I2C (SDA=GPIO%d SCL=GPIO%d). "
                      "Seguindo sem sensor; nova tentativa a cada %d s.",
                 numero, v->sda, v->scl, BUSCA_MS / 1000);
    } else {
        ESP_LOGW(TAG, "Vaga %d: HMC5883L (0x%02X) ausente; enderecos encontrados:%s",
                 numero, HMC_ADDR, achados);
    }
}

/* Cria o barramento e o handle do sensor. Nao fala com o sensor,
 * entao funciona mesmo sem nada ligado. */
static void barramento_inicia(vaga_t *v)
{
    i2c_master_bus_config_t bus_config = {
        .i2c_port = v->porta,
        .sda_io_num = v->sda,
        .scl_io_num = v->scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &v->bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = HMC_ADDR,
        .scl_speed_hz = 100000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(v->bus, &dev_cfg, &v->sensor));
    v->estado = SEM_SENSOR;
    v->proxima_busca = 0;   /* tenta ja na primeira volta do laco */
}

/* Acorda o MPU6050 e liga o bypass, expondo o HMC5883L no barramento.
 * Sem MPU6050 (modulo so com o HMC5883L) nao faz nada. */
static esp_err_t mpu_liga_bypass(const vaga_t *v)
{
    if (i2c_master_probe(v->bus, MPU_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MPU_ADDR,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t mpu;
    esp_err_t err = i2c_master_bus_add_device(v->bus, &cfg, &mpu);
    if (err != ESP_OK) return err;

    err = sensor_escreve(mpu, MPU_REG_PWR_MGMT_1, 0x00);        /* sai do sleep */
    if (err == ESP_OK) {
        err = sensor_escreve(mpu, MPU_REG_USER_CTRL, 0x00);     /* I2C mestre desligado */
    }
    if (err == ESP_OK) {
        err = sensor_escreve(mpu, MPU_REG_INT_PIN_CFG, 0x02);   /* bypass ligado */
    }

    i2c_master_bus_rm_device(mpu);
    if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
    return err;
}

/* SEM_SENSOR -> MEDINDO: liga o bypass, procura, configura e tira a referencia.
 * Devolve true se o sensor passou a medir. */
static bool sensor_conecta(vaga_t *v, int numero)
{
    /* Refeito a cada tentativa: o MPU6050 perde o bypass se ficar sem energia */
    esp_err_t err = mpu_liga_bypass(v);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Vaga %d: falha ao ligar o bypass do MPU6050: %s",
                 numero, esp_err_to_name(err));
    }

    if (i2c_master_probe(v->bus, HMC_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        if (!v->avisado) {          /* diagnostico so na primeira falha */
            barramento_varre(v, numero);
            v->avisado = true;
        }
        return false;
    }

    if (sensor_escreve(v->sensor, 0x00, 0x70) != ESP_OK ||  /* media de 8 amostras, 15 Hz */
        sensor_escreve(v->sensor, 0x01, 0x20) != ESP_OK ||  /* ganho +-1,3 Ga (1090 LSB/Ga) */
        sensor_escreve(v->sensor, 0x02, 0x00) != ESP_OK) {  /* medicao continua */
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(100));  /* primeira amostra (15 Hz) */

    /* Referencia: assume a vaga livre no momento em que o sensor aparece */
    float soma_x = 0, soma_y = 0, soma_z = 0;
    for (int i = 0; i < AMOSTRAS_REF; i++) {
        float x, y, z;
        if (sensor_le(v->sensor, &x, &y, &z) != ESP_OK) {
            return false;
        }
        soma_x += x;
        soma_y += y;
        soma_z += z;
        vTaskDelay(pdMS_TO_TICKS(70));  /* uma amostra nova a 15 Hz */
    }
    v->ref_x = soma_x / AMOSTRAS_REF;
    v->ref_y = soma_y / AMOSTRAS_REF;
    v->ref_z = soma_z / AMOSTRAS_REF;

    ESP_LOGI(TAG, "Vaga %d: sensor encontrado. Referencia X=%.3f Y=%.3f Z=%.3f",
             numero, v->ref_x, v->ref_y, v->ref_z);
    v->estado = MEDINDO;
    v->ocupada = false;
    v->contagem = 0;
    v->campo = 0;
    v->avisado = false;
    return true;
}

/* Acende verde (livre), vermelho (ocupada) ou nada (sem sensor) */
static void mostra_vaga(const vaga_t *v)
{
    bool medindo = (v->estado == MEDINDO);
    gpio_set_level(v->verde, medindo && !v->ocupada);
    gpio_set_level(v->vermelho, medindo && v->ocupada);
}

/* Um passo da maquina de estados. Devolve true se o que e publicado mudou. */
static bool vaga_atualiza(vaga_t *v, int numero, int64_t agora)
{
    if (v->estado == SEM_SENSOR) {
        if (agora < v->proxima_busca) return false;
        v->proxima_busca = agora + BUSCA_MS;
        if (!sensor_conecta(v, numero)) return false;
        mostra_vaga(v);
        return true;                         /* "-" -> livre */
    }

    float x, y, z;
    if (sensor_le(v->sensor, &x, &y, &z) != ESP_OK) {
        ESP_LOGW(TAG, "Vaga %d: sensor parou de responder. Seguindo sem sensor.", numero);
        v->estado = SEM_SENSOR;
        v->proxima_busca = agora + BUSCA_MS;
        mostra_vaga(v);
        return true;                         /* livre/ocupada -> "-" */
    }

    float dx = x - v->ref_x;
    float dy = y - v->ref_y;
    float dz = z - v->ref_z;
    v->campo = sqrtf(dx * dx + dy * dy + dz * dz);
    /* Histerese: o limite para liberar e menor que o para ocupar */
    bool leitura_ocupada = v->campo > (v->ocupada ? LIMITE_LIVRE : LIMITE_OCUPA);

    /* Debounce: so troca apos DEBOUNCE leituras seguidas discordando */
    if (leitura_ocupada == v->ocupada) {
        v->contagem = 0;
        return false;
    }
    if (++v->contagem < DEBOUNCE) return false;

    v->ocupada = leitura_ocupada;
    v->contagem = 0;
    mostra_vaga(v);
    return true;
}

/* Texto curto para o log: "-", "livre (0.012 G)" ou "ocupada (0.214 G)" */
static void vaga_texto(const vaga_t *v, char *buf, size_t n)
{
    if (v->estado == SEM_SENSOR) {
        snprintf(buf, n, "-");
    } else {
        snprintf(buf, n, "%s (%.3f G)", v->ocupada ? "ocupada" : "livre", v->campo);
    }
}

/* ------------------------------------------------------------------ */
/* MQTT                                                                */
/* ------------------------------------------------------------------ */

/* Publica o estado de uma vaga (retido, QoS 1). Sem sensor: ocupada=null. */
static void publica_vaga(int i)
{
    if (!mqtt_conectado) return;

    const vaga_t *v = &vagas[i];
    char topico[96], payload[64];
    snprintf(topico, sizeof topico, MQTT_APP "/" MQTT_SERIAL "/vaga/%d", i + 1);
    int n;
    if (v->estado == SEM_SENSOR) {
        n = snprintf(payload, sizeof payload, "{\"ocupada\":null,\"campo_gauss\":null}");
    } else {
        n = snprintf(payload, sizeof payload, "{\"ocupada\":%s,\"campo_gauss\":%.3f}",
                     v->ocupada ? "true" : "false", v->campo);
    }
    esp_mqtt_client_publish(mqtt, topico, payload, n, 1, 1);
}

static void mqtt_evento(void *arg, esp_event_base_t base, int32_t id, void *dados)
{
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT conectado");
        esp_mqtt_client_publish(mqtt, TOPICO_STATUS, "online", 0, 1, 1);
        mqtt_conectado = true;
        publicar_tudo = true;   /* o laco principal envia as vagas */
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT desconectado");
        mqtt_conectado = false;
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "Erro no MQTT");
        break;
    default:
        break;
    }
}

static void mqtt_inicia(void)
{
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = MQTT_URI,
        .credentials = {
            .client_id = MQTT_SERIAL,
            .username = MQTT_SERIAL,
            .authentication.password = MQTT_SENHA,
        },
        .session = {
            .keepalive = 30,
            .last_will = {
                .topic = TOPICO_STATUS,
                .msg = "offline",
                .qos = 1,
                .retain = 1,
            },
        },
    };
    mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, mqtt_evento, NULL);
    /* O cliente reconecta sozinho; pode iniciar antes de o Wi-Fi subir */
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt));
}

/* ------------------------------------------------------------------ */
/* Wi-Fi                                                               */
/* ------------------------------------------------------------------ */

static void wifi_evento(void *arg, esp_event_base_t base, int32_t id, void *dados)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi desconectado, tentando de novo...");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)dados;
        ESP_LOGI(TAG, "Wi-Fi conectado, IP " IPSTR, IP2STR(&ev->ip_info.ip));
    }
}

static void wifi_inicia(void)
{
    esp_err_t err = nvs_flash_init();   /* o driver de Wi-Fi usa a NVS */
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_evento, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_evento, NULL));

    wifi_config_t cfg = { 0 };
    strncpy((char *)cfg.sta.ssid, WIFI_SSID, sizeof cfg.sta.ssid);
    strncpy((char *)cfg.sta.password, WIFI_SENHA, sizeof cfg.sta.password);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
}

/* ------------------------------------------------------------------ */
/* Principal                                                           */
/* ------------------------------------------------------------------ */

void app_main(void)
{
    /* LEDs como saida (apagados ate o sensor da vaga aparecer) */
    for (int i = 0; i < NUM_VAGAS; i++) {
        gpio_num_t leds[] = { vagas[i].verde, vagas[i].vermelho };
        for (int j = 0; j < 2; j++) {
            gpio_reset_pin(leds[j]);
            gpio_set_direction(leds[j], GPIO_MODE_OUTPUT);
            gpio_set_level(leds[j], 0);
        }
        barramento_inicia(&vagas[i]);
    }

    /* Rede: independe dos sensores */
    wifi_inicia();
    mqtt_inicia();

    int64_t ultimo_envio = 0;

    while (1) {
        int64_t agora = agora_ms();
        bool mudou[NUM_VAGAS];

        for (int i = 0; i < NUM_VAGAS; i++) {
            mudou[i] = vaga_atualiza(&vagas[i], i + 1, agora);
        }

        for (int i = 0; i < NUM_VAGAS; i++) {
            char texto[32];
            vaga_texto(&vagas[i], texto, sizeof texto);
            ESP_LOGI(TAG, "Vaga %d: %s", i + 1, texto);
        }

        bool todas = publicar_tudo || (agora - ultimo_envio) >= HEARTBEAT_MS;
        if (mqtt_conectado) {
            for (int i = 0; i < NUM_VAGAS; i++) {
                if (todas || mudou[i]) publica_vaga(i);
            }
            if (todas) {
                publicar_tudo = false;
                ultimo_envio = agora;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(PERIODO_MS));
    }
}
