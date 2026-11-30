#include "simcom.h"
#include "at/sim_at.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "mqtt_at";

/* [CONNECT-URC] Tope de la transaccion ENTERA de AT+CMQTTCONNECT (respuesta + resultado),
 * contado desde que se manda el comando, igual que [START-URC].
 *
 * Antes eran dos esperas de 9 s: 9 s al OK y otros 9 s a la URC. Visto en campo con una
 * SIM sin credito (red e IP OK, el trafico no pasa): el modem no manda el OK, y recien a
 * los 21,6 s contesta "+CMQTTCONNECT: 0,15" + "ERROR" (formato c del manual, A7600 Series
 * AT Command Manual V1.01, 18.2.8). Cortar a los 9 s no ahorraba radio, porque el modem
 * seguia con el connect y no atendia nada mas: el AT+CFUN=0 siguiente quedaba en cola
 * 12,5 s y se comia ese "ERROR" como si fuera suyo.
 *
 * 25 s = los 21,6 s medidos mas margen. El manual no da Max Response Time. En el caso
 * normal no se paga nada: cmd_sync y wait_resp_for vuelven apenas llega la respuesta. */
#define MQTT_CONNECT_MAX_RESP_MS      25000U

/* [START-URC] Max Response Time de AT+CMQTTSTART y AT+CMQTTSTOP segun el A76XX Series
 * AT Command Manual V1.12, 18.2.1 y 18.2.2: 12000 ms. Es el tope de la transaccion
 * ENTERA (OK + URC), asi que se cuenta desde que se manda el comando y no se reinicia
 * al recibir el OK: en el peor caso se esperan 12 s, no 12 + 12.
 *
 * Solo se paga en el caso de falla. En el normal wait_resp_for() vuelve apenas llega
 * la URC (granularidad 20 ms); con el PDP ya activo son unos cientos de ms (en el
 * campo, START + ACCQ + CONNECT completos tardan ~600 ms).
 *
 * Por que no un tope mas corto: cortar antes del maximo documentado deja el servicio
 * a medio arrancar en el modem, que sobrevive al deep sleep. El ciclo siguiente se
 * encuentra con ERROR ("ya iniciado") y tiene que hacer el teardown completo, o sea
 * que se pierde el ciclo igual y encima se paga mas radio en el siguiente. */
#define MQTT_SERVICE_MAX_RESP_MS      12000U

/* [DISC-URC] AT+CMQTTDISC no tiene Max Response Time en el manual (18.2.9): el tope lo
 * pone el <timeout> que se le pasa, y al vencer el modem contesta el error el mismo.
 * Nuestro reloj arranca antes que el del modem (al mandar el comando, no al recibirlo),
 * y la URC tarda en volver. Ese desfasaje es de pocos ms (~2 ms por linea a 115200,
 * mas 20 ms de granularidad de wait_resp_for). El margen es un orden de magnitud mas,
 * para no cortar justo cuando el modem esta por avisar que fallo. Solo se paga si el
 * modem ya agoto su propio timeout. */
#define MQTT_DISC_URC_MARGIN_MS       200U

/* [CONNECT-URC] Presupuesto de AT+CMQTTDISC cuando se le pasa <timeout> 0 (sin timeout en
 * el modem). Antes reusaba el tope de 9 s del connect; se separo al subir ese a 25 s para
 * que el disconnect no cambie. */
#define MQTT_DISC_DEFAULT_BUDGET_MS   9000U

static simcom_responses_err_t mqtt_read_urc(const char *key_word, char *resp, char **data);

/**
 * [START-URC] Lo que queda de un presupuesto de budget_ms contado desde t0.
 * Nunca devuelve 0: wait_resp_for(0) significa "timeout por defecto", no "nada".
 * Con 1 ms igual revisa el buffer una vez antes de rendirse.
 */
static uint32_t mqtt_remaining_ms(TickType_t t0, uint32_t budget_ms)
{
    uint32_t elapsed = (uint32_t)pdTICKS_TO_MS(xTaskGetTickCount() - t0);
    return (elapsed < budget_ms) ? (budget_ms - elapsed) : 1U;
}

/**
 * [START-URC] Espera y parsea la URC de resultado de CMQTTSTART / CMQTTSTOP
 * ("+CMQTTSTART: <err>" / "+CMQTTSTOP: <err>"), que llega DESPUES del OK.
 * Devuelve SIM_AT_OK solo si <err> == 0.
 */
static simcom_err_t mqtt_service_wait_result(const char *key_word, TickType_t t0)
{
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "%s:", key_word);

    simcom_err_t err = simcom_wait_resp_for(prefix, mqtt_remaining_ms(t0, MQTT_SERVICE_MAX_RESP_MS));
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "No llego %s dentro de los %u ms del manual", prefix,
                 (unsigned)MQTT_SERVICE_MAX_RESP_MS);
        return SIMCOM_ERR_TIMEOUT;
    }

    char resp[SIM_AT_MAX_RESP_LEN];
    char *data = NULL;
    simcom_responses_err_t resp_err = mqtt_read_urc(key_word, resp, &data);
    if (resp_err != SIM_AT_RESPONSE_OK)
    {
        ESP_LOGE(TAG, "No se pudo leer %s: %s", prefix, simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    }

    int err_code;
    if (sscanf(data, "%d", &err_code) != 1)
        return SIM_AT_ERR_RESPONSE;

    if (err_code != SIM_MQTT_OK)
    {
        ESP_LOGE(TAG, "%s %d (%s)", prefix, err_code, simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_INTERNAL;
    }

    /* Latencia real de la URC: con esto se puede ajustar el tope con datos de campo. */
    ESP_LOGI(TAG, "%s 0 en %lu ms", prefix,
             (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - t0));
    return SIM_AT_OK;
}

/**
 * [URC-READ-FIX] Lee una URC diferida salteando el "OK" del comando.
 *
 * simcom_read_resp_values() devuelve COMMAND_OK apenas encuentra un "OK", aunque la
 * linea buscada venga DESPUES en el mismo buffer. Y es exactamente lo que pasa aca: el
 * modulo contesta "OK" y la URC junta, en el mismo chunk del UART:
 *
 *     <-- OK
 *     <-- +CMQTTCONNECT: 0,0
 *
 * Asi que hay que seguir leyendo mientras devuelva COMMAND_OK. Se sale ante la linea
 * buscada, ante un ERROR real, o cuando el buffer se vacia.
 *
 * NO se cambio la semantica de read_resp_values porque CMQTTACCQ y CMQTTREL dependen de
 * que COMMAND_OK signifique exito (en esos comandos el modulo contesta solo "OK" y la
 * linea "+CMQTTACCQ:" aparece unicamente ante error).
 */
static simcom_responses_err_t mqtt_read_urc(const char *key_word, char *resp, char **data)
{
    simcom_responses_err_t resp_err = SIM_AT_RESPONSE_ERR_COMMAND_INVALID;

    for (int i = 0; i < 8; i++)
    {
        resp_err = simcom_read_resp_values(resp, key_word, data);

        if (resp_err != SIM_AT_RESPONSE_COMMAND_OK)
            return resp_err;    // encontro la linea, un ERROR, o se quedo sin buffer
    }

    return resp_err;
}

const char* simcom_mqtt_err_to_str(sim_mqtt_err_codes_t err)
{
    switch (err)
    {
        case SIM_MQTT_OK:                                  return "Operation succeeded";
        case SIM_MQTT_ERR_FAIL:                            return "General failure";
        case SIM_MQTT_ERR_BAD_UTF8_STRING:                 return "Bad UTF-8 string";
        case SIM_MQTT_ERR_SOCK_CONNECT_FAIL:               return "Socket connect failed";
        case SIM_MQTT_ERR_SOCK_CREATE_FAIL:                return "Socket creation failed";
        case SIM_MQTT_ERR_SOCK_CLOSE_FAIL:                 return "Socket close failed";
        case SIM_MQTT_ERR_MSG_RECEIVE_FAIL:                return "Message receive failed";
        case SIM_MQTT_ERR_NETWORK_OPEN_FAIL:               return "Network open failed";
        case SIM_MQTT_ERR_NETWORK_CLOSE_FAIL:              return "Network close failed";
        case SIM_MQTT_ERR_NETWORK_NOT_OPENED:              return "Network not opened";
        case SIM_MQTT_ERR_CLIENT_INDEX:                    return "Invalid client index";
        case SIM_MQTT_ERR_NO_CONNECTION:                   return "No active connection";
        case SIM_MQTT_ERR_INVALID_PARAMETER:               return "Invalid parameter";
        case SIM_MQTT_ERR_NOT_SUPPORTED:                   return "Operation not supported";
        case SIM_MQTT_ERR_CLIENT_BUSY:                     return "Client is busy";
        case SIM_MQTT_ERR_REQUIRE_CONN_FAIL:               return "Require connection failed";
        case SIM_MQTT_ERR_SOCK_SEND_FAIL:                  return "Socket sending failed";
        case SIM_MQTT_ERR_TIMEOUT:                         return "Timeout occurred";
        case SIM_MQTT_ERR_TOPIC_EMPTY:                     return "Topic is empty";
        case SIM_MQTT_ERR_CLIENT_IN_USE:                   return "Client is already used";
        case SIM_MQTT_ERR_CLIENT_NOT_ACQUIRED:             return "Client not acquired";
        case SIM_MQTT_ERR_CLIENT_NOT_RELEASED:             return "Client not released";
        case SIM_MQTT_ERR_LEN_OUT_OF_RANGE:                return "Length out of range";
        case SIM_MQTT_ERR_NETWORK_OPENED:                  return "Network already opened";
        case SIM_MQTT_ERR_PACKET_FAIL:                     return "Packet failure";
        case SIM_MQTT_ERR_DNS:                             return "DNS error";
        case SIM_MQTT_ERR_SOCK_CLOSED_BY_SERVER:           return "Socket closed by server";
        case SIM_MQTT_ERR_CONN_REFUSED_BAD_PROTOCOL:       return "Connection refused: unaccepted protocol version";
        case SIM_MQTT_ERR_CONN_REFUSED_ID_REJECTED:        return "Connection refused: identifier rejected";
        case SIM_MQTT_ERR_CONN_REFUSED_SERVER_UNAVAILABLE: return "Connection refused: server unavailable";
        case SIM_MQTT_ERR_CONN_REFUSED_BAD_CREDENTIALS:    return "Connection refused: bad username or password";
        case SIM_MQTT_ERR_CONN_REFUSED_NOT_AUTHORIZED:     return "Connection refused: not authorized";
        case SIM_MQTT_ERR_HANDSHAKE_FAIL:                  return "Handshake failed";
        case SIM_MQTT_ERR_CERT_NOT_SET:                    return "Certificate not set";
        case SIM_MQTT_ERR_OPEN_SESSION_FAIL:               return "Open session failed";
        case SIM_MQTT_ERR_DISCONNECT_FAIL:                 return "Disconnect from server failed";
        default:                                           return "Unknown MQTT error";
    }
}

/**
 * [START-URC] Respuestas segun el manual (18.2.1):
 *   exito:        OK  ...  +CMQTTSTART: 0
 *   falla:        OK  ...  +CMQTTSTART: <err>
 *   ya arrancado: ERROR
 *
 * Antes se leia el OK y se buscaba la URC en el acto, sin esperarla. Si todavia no
 * habia llegado (el modem esta activando el PDP), el buffer estaba vacio y se
 * devolvia SIM_AT_ERR_RESPONSE: el mismo codigo que el caso "ya arrancado". El caller
 * lo tomaba como servicio heredado de otro ciclo, hacia el teardown y el reintento
 * caia en la misma carrera. Visto en campo incluso recien encendido el modem, donde
 * no puede haber nada heredado.
 *
 * Devuelve: SIM_AT_OK, SIM_AT_ERR_ALREADY (ya arrancado), SIMCOM_ERR_TIMEOUT (no llego
 * la URC), SIM_AT_ERR_INTERNAL (<err> != 0) o SIM_AT_ERR_RESPONSE.
 */
simcom_err_t simcom_mqtt_service_start(void)
{
    const TickType_t t0 = xTaskGetTickCount();

    simcom_err_t err = simcom_cmd_sync("AT+CMQTTSTART\r\n", MQTT_SERVICE_MAX_RESP_MS);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "Error with AT+CMQTTSTART commands: %s", simcom_err_to_str(err));
        return err;
    }

    // Fase 1: OK (o ERROR si ya estaba arrancado)
    char resp[SIM_AT_MAX_RESP_LEN];
    simcom_responses_err_t resp_err = simcom_resp_read_ok(resp);

    if (resp_err == SIM_AT_RESPONSE_ERR_COMMAND_ERROR)
    {
        ESP_LOGW(TAG, "MQTT ya se encuentra inicializado (ERROR response)");
        return SIM_AT_ERR_ALREADY;
    }

    if (resp_err != SIM_AT_RESPONSE_COMMAND_OK)
    {
        ESP_LOGE(TAG, "Ok response was not received: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    }

    // Fase 2: la URC con el resultado, que llega despues del OK
    return mqtt_service_wait_result("+CMQTTSTART", t0);
}

/**
 * [START-URC] Respuestas segun el manual (18.2.2):
 *   exito:        OK  ...  +CMQTTSTOP: 0
 *   falla:        +CMQTTSTOP: <err>  ERROR
 *   ya parado:    ERROR
 *
 * Antes se volvia apenas llegaba el OK, con el stop todavia en curso en el modem. Al
 * reiniciar el servicio (STOP y enseguida START) el START podia caer sobre un stop a
 * medio hacer. Ahora se espera la URC.
 */
simcom_err_t simcom_mqtt_service_stop(void)
{
    const TickType_t t0 = xTaskGetTickCount();

    simcom_err_t err = simcom_cmd_sync("AT+CMQTTSTOP\r\n", MQTT_SERVICE_MAX_RESP_MS);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "Error with AT+CMQTTSTOP commands: %s", simcom_err_to_str(err));
        return err;
    }

    // Fase 1: OK, ERROR solo (ya parado) o "+CMQTTSTOP: <err>" + ERROR (falla)
    char resp[SIM_AT_MAX_RESP_LEN];
    char *data = NULL;
    simcom_responses_err_t resp_err = simcom_read_resp_values(resp, "+CMQTTSTOP", &data);

    if (resp_err == SIM_AT_RESPONSE_COMMAND_OK)
        return mqtt_service_wait_result("+CMQTTSTOP", t0);    // Fase 2

    if (resp_err == SIM_AT_RESPONSE_ERR_COMMAND_ERROR)
    {
        ESP_LOGW(TAG, "MQTT service already stopped");
        return SIM_AT_OK;
    }

    if (resp_err == SIM_AT_RESPONSE_OK)
    {
        int err_code;
        if (sscanf(data, "%d", &err_code) != 1)
            return SIM_AT_ERR_RESPONSE;
        ESP_LOGE(TAG, "Error with stopping MQTT service: %s", simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_RESPONSE;
    }

    return SIM_AT_ERR_RESPONSE;
}

simcom_err_t simcom_mqtt_client_acquire(int client_index, const char* client_id)
{
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;
    if (client_id == NULL || strlen(client_id) > 128)
        return SIM_AT_ERR_INVALID_ARG;
    
    // Command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTACCQ=%d,\"%s\"\r\n", client_index, client_id);
    
    // Send command
    simcom_err_t err = simcom_cmd_sync(cmd, 9000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error with AT+CMQTTACCQ commands: %s", simcom_err_to_str(err));
        return err;
    }
        
    // Parse response
    char resp[SIM_AT_MAX_RESP_LEN];
    char *data;
    simcom_responses_err_t resp_err = simcom_read_resp_values(resp, "+CMQTTACCQ", &data);

    if (resp_err == SIM_AT_RESPONSE_COMMAND_OK)
        return SIM_AT_OK;
    
    if (resp_err == SIM_AT_RESPONSE_OK)
    {
        int aux, err_code;
        if (sscanf(data, "%d,%d", &aux, &err_code) != 2)
            return SIM_AT_ERR_RESPONSE;
        ESP_LOGE(TAG, "Error with acquiring MQTT client: %s", simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_RESPONSE;
    }

    return SIM_AT_ERR_RESPONSE;
}

simcom_err_t simcom_mqtt_client_release(int client_index)
{
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;  
    
    // Command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTREL=%d\r\n", client_index);
    
    // Send command    
    simcom_err_t err = simcom_cmd_sync(cmd, 9000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error with AT+CMQTTREL commands: %s", simcom_err_to_str(err));
        return err;
    }
    
    // Parse response
    char resp[SIM_AT_MAX_RESP_LEN];
    char *data;
    simcom_responses_err_t resp_err = simcom_read_resp_values(resp, "+CMQTTREL", &data);

    if (resp_err == SIM_AT_RESPONSE_COMMAND_OK)
        return SIM_AT_OK;
    
    if (resp_err == SIM_AT_RESPONSE_OK)
    {
        int aux, err_code;
        if (sscanf(data, "%d,%d", &aux, &err_code) != 2)
            return SIM_AT_ERR_RESPONSE;
        ESP_LOGE(TAG, "Error with acquiring MQTT client: %s", simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_RESPONSE;
    }

    return SIM_AT_OK;
}

simcom_err_t simcom_mqtt_server_connect(int client_index, const char* server_addr, int keepalive_time, int clean_session)
{
    //Sanity checks
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;

    int server_addr_len = strlen(server_addr);
    if (server_addr_len < 9 || server_addr_len > 256)
        return SIM_AT_ERR_INVALID_ARG;

    if (keepalive_time < 1 || keepalive_time > 64800)
        return SIM_AT_ERR_INVALID_ARG;

    if (clean_session != 0 && clean_session != 1)
        return SIM_AT_ERR_INVALID_ARG;

    //Build command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN,
             "AT+CMQTTCONNECT=%d,\"%s\",%d,%d\r\n",
             client_index, server_addr, keepalive_time, clean_session);

    /* [CONNECT-URC] El manual (18.2.8) da cuatro formatos de respuesta:
     *   a) OK + "+CMQTTCONNECT: <i>,0"        exito
     *   b) OK + "+CMQTTCONNECT: <i>,<err>"    falla
     *   c) "+CMQTTCONNECT: <i>,<err>" + ERROR falla, SIN OK (el caso visto sin credito)
     *   d) ERROR                              falla, sin resultado
     * cmd_sync vuelve con el OK (a, b) o con el ERROR (c, d). En (c) el resultado ya esta
     * en el buffer, y el ERROR que lo sigue lo descarta el cmd_sync del comando siguiente.
     * Todo se cuenta desde t0, asi que el peor caso son 25 s, no 25 + 25. */
    const TickType_t t0 = xTaskGetTickCount();

    simcom_err_t err = simcom_cmd_sync(cmd, MQTT_CONNECT_MAX_RESP_MS);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "AT+CMQTTCONNECT sin respuesta en %u ms: %s",
                 (unsigned)MQTT_CONNECT_MAX_RESP_MS, simcom_err_to_str(err));
        return err;
    }

    char resp[SIM_AT_MAX_RESP_LEN];
    char *data = NULL;

    simcom_responses_err_t resp_err = mqtt_read_urc("+CMQTTCONNECT", resp, &data);

    /* (a) o (b) con el resultado todavia en camino: el buffer se vacio tras el OK. */
    if (resp_err == SIM_AT_RESPONSE_ERR_COMMAND_INVALID)
    {
        err = simcom_wait_resp_for("+CMQTTCONNECT:", mqtt_remaining_ms(t0, MQTT_CONNECT_MAX_RESP_MS));
        if (err != SIM_AT_OK)
        {
            ESP_LOGE(TAG, "No llego +CMQTTCONNECT: dentro de los %u ms",
                     (unsigned)MQTT_CONNECT_MAX_RESP_MS);
            return SIMCOM_ERR_TIMEOUT;
        }
        resp_err = mqtt_read_urc("+CMQTTCONNECT", resp, &data);
    }

    if (resp_err == SIM_AT_RESPONSE_ERR_COMMAND_ERROR)   // (d)
    {
        ESP_LOGE(TAG, "AT+CMQTTCONNECT respondio ERROR sin resultado (%lu ms)",
                 (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - t0));
        return SIM_AT_ERR_RESPONSE;
    }

    if (resp_err != SIM_AT_RESPONSE_OK)
    {
        ESP_LOGE(TAG, "No se pudo leer +CMQTTCONNECT: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    }

    /* Latencia real del resultado, exito o falla: con esto se ajusta el tope con datos
     * de campo y se ve cuanto le cuesta al modem rendirse. */
    const unsigned long connect_ms = (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - t0);

    //Parse response
    ESP_LOGD(TAG, "[MQTT_CONNECT] data: %s", data);

    int client_id = -1;
    int err_code = -1;

    if (sscanf(data, "%d,%d", &client_id, &err_code) != 2)
        return SIM_AT_ERR_RESPONSE;

    ESP_LOGD(TAG, "[MQTT_CONNECT] parsed: client=%d err=%d", client_id, err_code);

    //Success cases
    if (err_code == 0 || err_code == 19)
    {
        if (err_code == 19)
            ESP_LOGD(TAG, "Reusing existing MQTT connection");

        ESP_LOGI(TAG, "+CMQTTCONNECT: %d en %lu ms", err_code, connect_ms);  // [CONNECT-URC]
        return SIM_AT_OK;
    }

    ESP_LOGE(TAG, "MQTT connect failed: %d (%s) en %lu ms",                   // [CONNECT-URC]
             err_code, simcom_mqtt_err_to_str(err_code), connect_ms);

    return SIM_AT_ERR_RESPONSE;
}

simcom_err_t simcom_mqtt_server_disconnect(int client_index, int timeout)
{
    //Initial checks
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;
    if (timeout < 0 || timeout > 180)
        return SIM_AT_ERR_INVALID_ARG;
    
    /* [DISC-URC] Respuestas segun el manual (18.2.9):
     *   exito:  +CMQTTDISC: <idx>,0  OK        o bien   OK  ...  +CMQTTDISC: <idx>,0
     *   falla:  OK  ...  +CMQTTDISC: <idx>,<err>   /   ERROR   /   +CMQTTDISC: <idx>,<err>  ERROR
     *
     * Antes, en el caso "OK y despues la URC" se buscaba la URC en el acto, sin
     * esperarla. Si todavia no habia llegado, se devolvia SIM_AT_ERR_RESPONSE SIN LOG, y
     * simcom_module_mqtt_stop() cortaba ahi: no se ejecutaban ni CMQTTREL ni CMQTTSTOP.
     * Visto en campo en todos los ciclos de la v0.5.1 previa a este fix.
     *
     * Presupuesto: el <timeout> que se le pasa al modem + MQTT_DISC_URC_MARGIN_MS, para
     * toda la transaccion (en la primera variante de exito el OK llega recien al final). */
    const uint32_t budget_ms = (timeout > 0)
        ? (uint32_t)timeout * 1000U + MQTT_DISC_URC_MARGIN_MS
        : MQTT_DISC_DEFAULT_BUDGET_MS;      // <timeout> 0 = sin timeout en el modem
    const TickType_t t0 = xTaskGetTickCount();

    //Build command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTDISC=%d,%d\r\n", client_index, timeout);

    //Send command
    simcom_err_t err = simcom_cmd_sync(cmd, budget_ms);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "Error with AT+CMQTTDISC commands: %s", simcom_err_to_str(err));
        return err;
    }

    // Fase 1: la URC antes del terminador, un OK solo, o ERROR
    char resp[SIM_AT_MAX_RESP_LEN];
    char *data = NULL;
    simcom_responses_err_t resp_err = simcom_read_resp_values(resp, "+CMQTTDISC", &data);

    // Fase 2: si vino el OK primero, la URC llega despues
    if (resp_err == SIM_AT_RESPONSE_COMMAND_OK)
    {
        err = simcom_wait_resp_for("+CMQTTDISC:", mqtt_remaining_ms(t0, budget_ms));
        if (err != SIM_AT_OK)
        {
            ESP_LOGE(TAG, "No llego +CMQTTDISC: dentro de %lu ms", (unsigned long)budget_ms);
            return SIMCOM_ERR_TIMEOUT;
        }
        resp_err = mqtt_read_urc("+CMQTTDISC", resp, &data);
    }

    if (resp_err == SIM_AT_RESPONSE_ERR_COMMAND_ERROR)
    {
        ESP_LOGE(TAG, "AT+CMQTTDISC: ERROR");
        return SIM_AT_ERR_RESPONSE;
    }

    if (resp_err != SIM_AT_RESPONSE_OK)
    {
        ESP_LOGE(TAG, "No se pudo leer +CMQTTDISC: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    }

    int aux, err_code;
    if (sscanf(data, "%d,%d", &aux, &err_code) != 2)
        return SIM_AT_ERR_RESPONSE;

    if (err_code != SIM_MQTT_OK)
    {
        ESP_LOGE(TAG, "Error disconnecting MQTT server: %s", simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_RESPONSE;
    }

    ESP_LOGI(TAG, "+CMQTTDISC: 0 en %lu ms",
             (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - t0));
    return SIM_AT_OK;
}

simcom_err_t simcom_mqtt_topic_set(int client_index, const char* topic)
{
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;
    int topic_len = strlen(topic);
    if (topic == NULL || topic_len > 1024)
        return SIM_AT_ERR_INVALID_ARG;
    
    // Command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTTOPIC=%d,%d\r\n", client_index, (int)strlen(topic));
    
    // Send command
    simcom_err_t err = simcom_cmd_sync(cmd, 2000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error with AT+CMQTTTOPIC commands: %s", simcom_err_to_str(err));
        return err;
    }
    
    // No se analiza el error en caso que falle

    // Wait for input response
    char resp[SIM_AT_MAX_RESP_LEN];    
    simcom_get_resp(resp);
    if (strstr(resp, ">") == NULL)
       return SIM_AT_ERR_RESPONSE; 
    
    // Send topic
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "%s\r\n", topic);
    err = simcom_cmd_sync(cmd, 9000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error sending topic: %s", simcom_err_to_str(err));
        return err;
    }
    
    // Read OK response
    simcom_responses_err_t resp_err = simcom_resp_read_ok(resp);
    if (resp_err != SIM_AT_RESPONSE_COMMAND_OK)
    {
        ESP_LOGE(TAG, "Ok response was not received: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    } 
    
    return SIM_AT_OK;
}

simcom_err_t simcom_mqtt_payload_set(int client_index, const char* payload)
{
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;
    int payload_len = strlen(payload);
    if (payload == NULL || payload_len > 10240)
        return SIM_AT_ERR_INVALID_ARG;

    // Command
    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTPAYLOAD=%d,%d\r\n", client_index, (int)strlen(payload));
    
    // Send command
    simcom_err_t err = simcom_cmd_sync(cmd, 2000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error with AT+CMQTTPAYLOAD commands: %s", simcom_err_to_str(err));
        return err;
    }
    
    // Wait for input respose
    char resp[SIM_AT_MAX_RESP_LEN];    
    simcom_get_resp(resp);
    if (strstr(resp, ">") == NULL)
       return SIM_AT_ERR_RESPONSE; // TODO: Poner otro, o analizar el error después
    
    // Send payload
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "%s\r\n", payload);
    err = simcom_cmd_sync(cmd, 2000);
    if (err != SIM_AT_OK)
    {   
        ESP_LOGE(TAG, "Error sending payload: %s", simcom_err_to_str(err));
        return err;
    }
    
    // Read OK response
    simcom_responses_err_t resp_err = simcom_resp_read_ok(resp);
    if (resp_err != SIM_AT_RESPONSE_COMMAND_OK)
    {
        ESP_LOGE(TAG, "Ok response was not received: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    } 
    
    return SIM_AT_OK;  
}

simcom_err_t simcom_mqtt_publish(int client_index, int qos, int pub_timeout)
{
    if (client_index != 0 && client_index != 1)
        return SIM_AT_ERR_INVALID_ARG;
    if (qos < 0 || qos > 2)
        return SIM_AT_ERR_INVALID_ARG;
    if (pub_timeout < 1 || pub_timeout > 180)
        return SIM_AT_ERR_INVALID_ARG;

    char cmd[SIM_AT_MAX_CMD_LEN];
    snprintf(cmd, SIM_AT_MAX_CMD_LEN, "AT+CMQTTPUB=%d,%d,%d\r\n", client_index, qos, pub_timeout);

    simcom_err_t err = simcom_cmd_sync(cmd, pub_timeout * 1000);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "Error with AT+CMQTTPUB commands: %s", simcom_err_to_str(err));
        return err;
    }

    /* [ASYNC-FIX] Esperar la URC real +CMQTTPUB, no asumir con el OK inicial.
     *
     * Antes: loop de (pub_timeout*1000)/200 vueltas, o sea 100 con pub_timeout=20. Cada
     * vuelta en vacio llamaba a read_resp_values y dejaba un log, con el modem prendido
     * esperando. Ahora es una espera por contenido, de 20 ms de granularidad. */
    char resp[SIM_AT_MAX_RESP_LEN];
    char *data = NULL;

    err = simcom_wait_resp_for("+CMQTTPUB:", (uint32_t)pub_timeout * 1000U);
    if (err != SIM_AT_OK)
    {
        ESP_LOGE(TAG, "No +CMQTTPUB URC received (%s)", simcom_err_to_str(err));
        return SIM_AT_ERR_RESPONSE;
    }

    simcom_responses_err_t resp_err = mqtt_read_urc("+CMQTTPUB", resp, &data);
    if (resp_err != SIM_AT_RESPONSE_OK)
    {
        ESP_LOGE(TAG, "No se pudo leer +CMQTTPUB: %s", simcom_resp_err_to_str(resp_err));
        return SIM_AT_ERR_RESPONSE;
    }

    int aux, err_code;
    if (sscanf(data, "%d,%d", &aux, &err_code) != 2)
        return SIM_AT_ERR_RESPONSE;

    if (err_code != SIM_MQTT_OK)
    {
        ESP_LOGE(TAG, "Error publishing MQTT message: %s", simcom_mqtt_err_to_str(err_code));
        return SIM_AT_ERR_RESPONSE;
    }

    return SIM_AT_OK;
}