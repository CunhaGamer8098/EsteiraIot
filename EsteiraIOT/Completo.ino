#include <Stepper.h>
#include <WiFiS3.h>        // Arduino UNO R4 (substitui o WiFi.h do ESP32)
#include <PubSubClient.h>

//CONFIGURACOES WIFI E MQTT

//curl mqtt://broker.emqx.io/projeto/esteira/medidas --output - --trace -
//conexao broker no html dashboard: wss://broker.emqx.io:8084/mqtt
//topicos: projeto/esteira/medidas, /altura, /largura, /motor_parede, /motor_esteira, /infravermelho

const char* ssid = "Gabriel";
const char* password = "";

const char *mqtt_broker = "broker.emqx.io";
const char *mqtt_username = "emqx";
const char *mqtt_password = "public";
const int mqtt_port = 1883;

WiFiClient espClient;
PubSubClient client(espClient);

//TOPICOS MQTT (todos derivam de projeto/esteira; "medidas" nao mudou)

const char* topicoMedidas       = "projeto/esteira/medidas";
const char* topicoAltura        = "projeto/esteira/altura";
const char* topicoLargura       = "projeto/esteira/largura";
const char* topicoMotorParede   = "projeto/esteira/motor_parede";
const char* topicoMotorEsteira  = "projeto/esteira/motor_esteira";
const char* topicoInfravermelho = "projeto/esteira/infravermelho";

//ESTEIRA — AGORA MOTOR DE PASSO (substitui o motor DC + L298N)

// ATENCAO: nos pinos 0 e 1 do Arduino R4 fica o Serial1 (RX/TX fisicos).
// Como este sketch so usa a Serial nativa via USB para debug, os pinos 0 e 1
// ficam livres para uso como saida digital comum. Ainda assim, e mais seguro
// desconectar o driver (ULN2003) desses dois pinos na hora de regravar a
// placa, porque alguns bootloaders tocam esses pinos durante o upload/reset.
const int pinosEsteira[4] = {0, 1, 2, 3}; // IN1, IN2, IN3, IN4 do driver

bool esteiraLigada = false;
int passoAtualEsteira = 0;
int sentidoEsteira = -1; // +1 = sentido original do código, -1 = invertido. Troque aqui se o sentido ficar errado de novo (alternativa: trocar fisicamente 2 dos 4 fios do driver)
unsigned long ultimoPassoEsteira = 0;
const unsigned long intervaloPassoEsteira = 2000; // microssegundos entre passos (ajusta a velocidade)

// sequencia de passo completo (full-step) para motor 28BYJ-48 via ULN2003
const int sequenciaPasso[4][4] = {
  {1, 0, 0, 1},
  {1, 1, 0, 0},
  {0, 1, 1, 0},
  {0, 0, 1, 1}
};

//MOTOR DE PASSO DA PAREDE (sem alteracao)

const int passosPorVolta = 2048;

Stepper motor(passosPorVolta, 8, 10, 9, 11);

const int CURSO_MAX_PASSOS = 2200;

int posicaoParede = 0;

//SENSORES

const int sensorIR = 12;

const int trigAltura = 4;
const int echoAltura = 5;

const int trigLargura = 6;
const int echoLargura = 7;

//LED DE STATUS DO MQTT

const int pinStatusLED = LED_BUILTIN;
unsigned long ultimoPiscarLED = 0;
bool estadoLED = false;
const unsigned long intervaloPiscarLED = 250; // ms, so quando desconectado

//PARAMETROS DE MEDICAO

const float velocidadeEsteira = 8.0; // cm/s — recalibrar se o passo a passo correr mais devagar
const float margemErro = 1.5;

const float alturaReferencia = 9.6;
const float larguraReferencia = 16.5; // AJUSTAR

//PUBLICACAO PERIODICA DE ALTURA/LARGURA (independente da deteccao de peca)

unsigned long ultimaPublicacaoSensores = 0;
const unsigned long intervaloPublicacaoSensores = 500; // ms

//RECONEXAO MQTT NAO BLOQUEANTE
// (o reconnect antigo usava um while(...) + delay(2000) que travava o loop
// inteiro — isso impediria o LED de piscar e o bloqueio da esteira de reagir
// em tempo real, entao virou uma tentativa "a cada X ms" dentro do loop)

unsigned long ultimaTentativaMQTT = 0;
const unsigned long intervaloTentativaMQTT = 2000; // ms

//CONTROLE

int estadoAnterior = LOW;

//WIFI

void conectarWifi() {

  WiFi.begin(ssid, password);

  Serial.print("Conectando WiFi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("WiFi conectado");
}

//MQTT

void tentarReconectarMQTT() {

  if (client.connected()) {
    return;
  }

  unsigned long agora = millis();

  if (agora - ultimaTentativaMQTT < intervaloTentativaMQTT) {
    return;
  }

  ultimaTentativaMQTT = agora;

  Serial.print("Conectando MQTT...");

  String clientId = "ClassificadorLEGO-";
  clientId += String(random(0xffff), HEX);

  if (client.connect(
        clientId.c_str(),
        mqtt_username,
        mqtt_password)) {

    Serial.println(" conectado");

  } else {

    Serial.print(" falhou rc=");
    Serial.println(client.state());
  }
}

void enviarMQTT(
    float altura,
    float largura,
    float comprimento,
    float volume) {

  String payload = "{";

  payload += "\"altura\":";
  payload += String(altura, 2);

  payload += ",\"largura\":";
  payload += String(largura, 2);

  payload += ",\"comprimento\":";
  payload += String(comprimento, 2);

  payload += ",\"volume\":";
  payload += String(volume, 2);

  payload += "}";

  client.publish(
      topicoMedidas,
      payload.c_str());

  Serial.println("Dados enviados MQTT");
}

void publicarEstadoMotor(const char* topico, bool ligado) {

  if (!client.connected()) {
    return;
  }

  client.publish(topico, ligado ? "ligado" : "desligado");
}

void publicarInfravermelho(int estado) {

  if (!client.connected()) {
    return;
  }

  client.publish(
      topicoInfravermelho,
      estado == HIGH ? "detectado" : "livre");
}

void publicarLeiturasPeriodicas() {

  if (!client.connected()) {
    return;
  }

  unsigned long agora = millis();

  if (agora - ultimaPublicacaoSensores < intervaloPublicacaoSensores) {
    return;
  }

  ultimaPublicacaoSensores = agora;

  float altura = calcularAltura(trigAltura, echoAltura);
  float largura = calcularLargura(trigLargura, echoLargura);

  client.publish(topicoAltura, String(altura, 2).c_str());
  client.publish(topicoLargura, String(largura, 2).c_str());
}

//LED DE STATUS
// aceso fixo = MQTT conectado · piscando = tentando conectar/sem conexao

void atualizarLEDStatus() {

  if (client.connected()) {

    digitalWrite(pinStatusLED, HIGH);

  } else {

    unsigned long agora = millis();

    if (agora - ultimoPiscarLED >= intervaloPiscarLED) {

      ultimoPiscarLED = agora;
      estadoLED = !estadoLED;
      digitalWrite(pinStatusLED, estadoLED);
    }
  }
}

//SETUP

void setup() {

  Serial.begin(115200);

  randomSeed(micros());

  for (int i = 0; i < 4; i++) {
    pinMode(pinosEsteira[i], OUTPUT);
    digitalWrite(pinosEsteira[i], LOW);
  }

  pinMode(pinStatusLED, OUTPUT);

  motor.setSpeed(15);

  pinMode(sensorIR, INPUT);

  pinMode(trigAltura, OUTPUT);
  pinMode(echoAltura, INPUT);

  pinMode(trigLargura, OUTPUT);
  pinMode(echoLargura, INPUT);

  estadoAnterior = digitalRead(sensorIR);

  conectarWifi();

  client.setServer(mqtt_broker, mqtt_port);

  Serial.println("Sistema iniciado");
}

//LOOP

void loop() {

  tentarReconectarMQTT();

  if (client.connected()) {
    client.loop();
  }

  atualizarLEDStatus();
  atualizarEsteira();

  bool mqttOk = client.connected();

  int estado = digitalRead(sensorIR);

  if (estado != estadoAnterior) {
    publicarInfravermelho(estado);
  }

  if (!mqttOk) {

    // SEM MQTT CONECTADO: esteira e protocolo de deteccao ficam bloqueados
    desligarEsteira();
    estadoAnterior = estado;
    return;
  }

  // A PARTIR DAQUI O MQTT ESTA OK — esteira roda normalmente
  if (!esteiraLigada) {
    ligarEsteira();
    publicarEstadoMotor(topicoMotorEsteira, true);
  }

    //PECA DETECTADA

  if (estado == HIGH && estadoAnterior == LOW) {

    Serial.println();
    Serial.println("PECA DETECTADA");

      //1 - PARA ESTEIRA

    desligarEsteira();
    publicarEstadoMotor(topicoMotorEsteira, false);

      //2 - FECHA PAREDE

    publicarEstadoMotor(topicoMotorParede, true);
    fecharParede();

    delay(1000);

      //3 - ABRE PAREDE

    separarParede();
    publicarEstadoMotor(topicoMotorParede, false);

    delay(500);

      //4 - RELIGA A ESTEIRA

    ligarEsteira();
    publicarEstadoMotor(topicoMotorEsteira, true);

      //5 - MEDIR COMPRIMENTO A PECA ESTA EM MOVIMENTO

    float comprimento =
        calcularComprimento(
            trigAltura,
            echoAltura);

      //6 - MEDIR ALTURA

    float altura =
        calcularAltura(
            trigAltura,
            echoAltura);

      //7 - MEDIR LARGURA

    float largura =
        calcularLargura(
            trigLargura,
            echoLargura);

      //8 - CALCULAR VOLUME

    float volume =
        altura *
        largura *
        comprimento;

      //9 - EXIBIR

    Serial.println();
    Serial.println("===== RESULTADO =====");

    Serial.print("Altura: ");
    Serial.print(altura);
    Serial.println(" cm");

    Serial.print("Largura: ");
    Serial.print(largura);
    Serial.println(" cm");

    Serial.print("Comprimento: ");
    Serial.print(comprimento);
    Serial.println(" cm");

    Serial.print("Volume: ");
    Serial.print(volume);
    Serial.println(" cm3");

      //10 - MQTT

    if (
        altura > 0 &&
        largura > 0 &&
        comprimento > 0
       )
    {
        enviarMQTT(
            altura,
            largura,
            comprimento,
            volume);
    }
  }

  estadoAnterior = estado;

  publicarLeiturasPeriodicas();
}

//ESTEIRA (MOTOR DE PASSO) — avanco continuo nao bloqueante

void aplicarPassoEsteira(int passo) {

  for (int i = 0; i < 4; i++) {
    digitalWrite(pinosEsteira[i], sequenciaPasso[passo][i]);
  }
}

void atualizarEsteira() {

  if (!esteiraLigada) {
    return;
  }

  unsigned long agora = micros();
  unsigned long decorrido = agora - ultimoPassoEsteira;

  int passosPendentes = decorrido / intervaloPassoEsteira;

  if (passosPendentes <= 0) {
    return;
  }

  // Evita uma rajada enorme se o loop ficou preso por muito tempo.
  // (no R4 WiFi, client.loop() pode demorar mais que o esperado por causa
  // da ponte serial com o modulo ESP32-S3 — isso atrasa as chamadas a esta
  // funcao durante o funcionamento normal e deixa a esteira mais lenta do
  // que durante a medicao, que roda num laco dedicado sem MQTT no meio)
  if (passosPendentes > 50) {
    passosPendentes = 50;
  }

  for (int i = 0; i < passosPendentes; i++) {
    passoAtualEsteira = (passoAtualEsteira + sentidoEsteira + 4) % 4;
    aplicarPassoEsteira(passoAtualEsteira);
  }

  ultimoPassoEsteira += (unsigned long)passosPendentes * intervaloPassoEsteira;
}

void ligarEsteira() {
  esteiraLigada = true;
}

void desligarEsteira() {

  esteiraLigada = false;

  for (int i = 0; i < 4; i++) {
    digitalWrite(pinosEsteira[i], LOW);
  }
}

//PAREDE

void fecharParede() {

  int passos =
      CURSO_MAX_PASSOS - posicaoParede;

  if (passos > 0) {

    motor.step(passos);

    posicaoParede += passos;
  }
}

void separarParede() {

  int passos = posicaoParede;

  if (passos > 0) {

    motor.step(-passos);

    posicaoParede -= passos;
  }
}

//ULTRASSONICO

float calcularDistancia(
    int trig,
    int echo,
    float referencia) {

  digitalWrite(trig, LOW);
  delayMicroseconds(2);

  digitalWrite(trig, HIGH);
  delayMicroseconds(10);

  digitalWrite(trig, LOW);

  unsigned long duracao =
      pulseIn(echo, HIGH, 30000);

  if (duracao == 0) {
    return -1;
  }

  float distancia =
      duracao * 0.0343 / 2.0;

  float medida =
      referencia - distancia;

  if (medida < 0) {
    medida = 0;
  }

  return medida;
}

//ALTURA

float calcularAltura(int trig, int echo) {

  float altura =
      calcularDistancia(
          trig,
          echo,
          alturaReferencia);

  return altura;
}

//LARGURA

float calcularLargura(int trig, int echo) {

  float largura =
      calcularDistancia(
          trig,
          echo,
          larguraReferencia);

  return largura;
}

//COMPRIMENTO

float calcularComprimento(
    int trig,
    int echo) {

  float leitura;

  Serial.println(
      "Aguardando passagem da peca...");

  do {

    atualizarEsteira(); // mantem o passo a passo girando durante a espera

    leitura =
        calcularDistancia(
            trig,
            echo,
            alturaReferencia);

  } while (leitura <= margemErro);

  unsigned long inicio =
      millis();

  int leiturasAusentes = 0;

  while (leiturasAusentes < 2) {

    atualizarEsteira(); // idem, durante a medicao

    leitura =
        calcularDistancia(
            trig,
            echo,
            alturaReferencia);

    if (leitura < 0) {
      continue;
    }

    if (leitura <= margemErro) {

      leiturasAusentes++;

    } else {

      leiturasAusentes = 0;
    }
  }

  unsigned long fim =
      millis();

  float segundos =
      (fim - inicio) / 1000.0;

  float comprimento =
      velocidadeEsteira *
      segundos;

  return comprimento;
}
