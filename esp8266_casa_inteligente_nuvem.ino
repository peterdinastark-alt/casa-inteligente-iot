#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <LittleFS.h>   // base de dados (histórico)
#include <ESP8266HTTPClient.h>   // modo online (Telegram)
#include <WiFiClientSecure.h>
#include <time.h>

// ======================================================
// WI-FI (modo ponto de acesso) E LOGIN DA PÁGINA
// ======================================================
// TROQUE ESTAS SENHAS ANTES DE USAR!
const char* ssid = "Casa_Controle";
const char* password = "troque_esta_senha";   // mínimo 8 caracteres
const char* USUARIO = "admin";
const char* SENHA_WEB = "troque_esta_senha_web";

ESP8266WebServer server(80);

// ======================================================
// LIGAÇÕES
// ======================================================
// Serial (GPIO1 TX / GPIO3 RX) <-> Arduino, SEMPRE via conversor de nível.
// ATENÇÃO: ao gravar o ESP por USB, desconecte os fios TX/RX do Arduino,
// pois a gravação usa essa mesma serial.
#define LED_STATUS 4
#define SENSOR_MAG_GARAGEM 5   // HIGH = garagem aberta (ímã afastado)

// ======================================================
// VARIÁVEIS
// ======================================================
// Sensor da garagem (com debounce)
bool garagemAberta = false;
bool leituraAnterior = false;
unsigned long tMudanca = 0;
unsigned long tReenvio = 0;

// Últimos dados recebidos do Arduino
String dTemp = "--", dHum = "--", dPir = "0", dPorta = "0";
String dGaragem = "0", dDist = "--", dModo = "--", dAlarme = "1";
String dCooler = "0", dAlerta = "0";   // 0 = nenhum; 1 = porta, 2 = garagem, 4 = objeto
String dLuzes = "0", dLim = "--";      // luzes ligadas (1 sala, 2 quarto, 4 cozinha) e limite do cooler
unsigned long ultimoDado = 0;

// Buffer da linha recebida do Arduino
char linha[160];
uint8_t idxLinha = 0;

// ======================================================
// MODO ONLINE (OPCIONAL) - hotspot do telemóvel
// ======================================================
// O sistema continua a funcionar 100 % offline (rede Casa_Controle).
// Se ONLINE_ATIVO = true, o ESP também se liga ao hotspot de um telemóvel
// (modo AP + STA) e passa a ter:
//   1) Data e hora reais (NTP) no histórico.
//   2) Avisos no Telegram: alerta de porta/garagem/objeto, falta de
//      comunicação com o Arduino e temperatura elevada.
//
// ATENÇÃO:
// - Use o hotspot na banda de 2,4 GHz (o ESP8266 não liga em 5 GHz).
// - NÃO envie a senha do hotspot, o token e o chat id para o GitHub.
// - O Telegram usa HTTPS sem validar o certificado (setInsecure), o que é
//   aceitável para um protótipo, mas deve constar nas limitações.
// - Ao ligar ao hotspot, a rede Casa_Controle pode mudar de canal.
// ======================================================
const bool ONLINE_ATIVO = false;                    // true = tenta ligar ao hotspot
const char* HOTSPOT_SSID = "troque_nome_do_hotspot";
const char* HOTSPOT_SENHA = "troque_senha_do_hotspot";
const char* TELEGRAM_TOKEN = "";                    // do @BotFather (vazio = sem Telegram)
const char* TELEGRAM_CHAT_ID = "";                  // o seu chat id
const long FUSO_HORARIO_S = 3600;                   // Angola = UTC+1 = 3600 s (sem horário de verão)

bool autenticado();
void registrarEvento(const char* tipo, const String& detalhe);
void nuvemEnfileirar(const char* tipo, const String& detalhe);

bool netOk = false;                  // ligado ao hotspot
bool ntpIniciado = false;
bool horaOk = false;                 // hora real já sincronizada
unsigned long tTentaWifi = 0;

const int TG_FILA = 4;
String tgFila[TG_FILA];
int tgN = 0;
unsigned long tTgUltimo = 0;
int tgTentativas = 0;
int tgEstado = 0;                    // 0 = ainda não enviou, 1 = ok, 2 = falha

int tgAl = 0;
unsigned long tgUltAl[3] = {0, 0, 0};
bool tgArduinoOn = false;
bool tgViuArduino = false;
bool tgTempAlta = false;

// Data e hora reais: dd/mm/aa hh:mm:ss
String horaReal() {
  time_t t = time(nullptr);
  struct tm info;
  localtime_r(&t, &info);
  char b[40];
  snprintf(b, sizeof(b), "%02d/%02d/%02d %02d:%02d:%02d", info.tm_mday, info.tm_mon + 1,
           (info.tm_year + 1900) % 100, info.tm_hour, info.tm_min, info.tm_sec);
  return String(b);
}

// Hora real, se houver; senão, tempo desde que o ESP ligou
String marcaTempo() {
  if (horaOk) return horaReal();
  unsigned long s = millis() / 1000;
  char b[32];
  snprintf(b, sizeof(b), "%02lu:%02lu:%02lu", s / 3600, (s / 60) % 60, s % 60);
  return String(b);
}

bool telegramConfigurado() {
  return strlen(TELEGRAM_TOKEN) > 10 && strlen(TELEGRAM_CHAT_ID) > 0;
}

String jsonEscape(const String& s) {
  String r;
  for (unsigned int i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') {
      r += '\\';
      r += c;
    } else if (c == '\n') {
      r += "\\n";
    } else if ((unsigned char)c >= 0x20) {
      r += c;
    }
  }
  return r;
}

// Envia uma mensagem (bloqueia alguns segundos)
bool telegramEnviar(const String& texto) {
  if (!telegramConfigurado() || WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure cli;
  cli.setInsecure();
  cli.setBufferSizes(1024, 512);

  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + TELEGRAM_TOKEN + "/sendMessage";
  if (!http.begin(cli, url)) return false;
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(6000);

  String corpo = String("{\"chat_id\":\"") + TELEGRAM_CHAT_ID + "\",\"text\":\"" +
                 jsonEscape(texto) + "\"}";
  int cod = http.POST(corpo);
  http.end();
  return cod == 200;
}

// Coloca a mensagem na fila (se cheia, descarta a mais antiga)
void telegramAvisar(const String& texto) {
  if (!telegramConfigurado()) return;
  if (tgN == TG_FILA) {
    for (int i = 1; i < TG_FILA; i++) tgFila[i - 1] = tgFila[i];
    tgN--;
  }
  tgFila[tgN++] = texto;
}

void tgRemoverPrimeira() {
  for (int i = 1; i < tgN; i++) tgFila[i - 1] = tgFila[i];
  if (tgN > 0) tgN--;
}

// Envia uma mensagem da fila de cada vez (5 s entre mensagens; 30 s após falha)
void telegramProcessar() {
  if (tgN == 0 || WiFi.status() != WL_CONNECTED) return;
  unsigned long agora = millis();
  unsigned long espera = tgTentativas ? 30000UL : 5000UL;
  if (tTgUltimo != 0 && agora - tTgUltimo < espera) return;
  tTgUltimo = agora;

  if (telegramEnviar(tgFila[0])) {
    tgRemoverPrimeira();
    tgTentativas = 0;
    tgEstado = 1;
  } else {
    tgEstado = 2;
    if (++tgTentativas >= 3) {          // desiste desta mensagem após 3 falhas
      tgRemoverPrimeira();
      tgTentativas = 0;
    }
  }
}

// O que merece aviso no Telegram
void onlineAvisos() {
  if (!telegramConfigurado()) return;
  unsigned long agora = millis();

  bool online = (ultimoDado != 0) && (agora - ultimoDado < 6000);
  if (online != tgArduinoOn) {
    if (tgViuArduino) {
      telegramAvisar(online ? "Comunicacao com o Arduino restabelecida. " + marcaTempo()
                            : "Sem comunicacao com o Arduino. " + marcaTempo());
    }
    tgArduinoOn = online;
    if (online) tgViuArduino = true;
  }
  if (!online) return;

  // Alertas de segurança (1 = porta, 2 = garagem, 4 = objeto); no máximo 1 por minuto de cada tipo
  const char* nomes[3] = {"porta aberta sem autorizacao", "garagem aberta sem autorizacao",
                          "objeto parado perto da garagem"};
  int al = dAlerta.toInt();
  int novos = al & ~tgAl;
  for (int b = 0; b < 3; b++) {
    if ((novos & (1 << b)) && (tgUltAl[b] == 0 || agora - tgUltAl[b] > 60000UL)) {
      tgUltAl[b] = agora;
      telegramAvisar(String("ALERTA: ") + nomes[b] + ". " + marcaTempo());
    }
  }
  tgAl = al;

  // Temperatura elevada
  bool ta = (dTemp != "NAN" && dTemp != "--" && dTemp.toFloat() >= 35.0);
  if (ta && !tgTempAlta) telegramAvisar("Temperatura elevada: " + dTemp + " C. " + marcaTempo());
  tgTempAlta = ta;
}

// Chamada a cada volta do loop()
void onlineAtualizar() {
  if (!ONLINE_ATIVO || strlen(HOTSPOT_SSID) == 0) return;
  unsigned long agora = millis();

  bool ligado = (WiFi.status() == WL_CONNECTED);
  if (ligado != netOk) {
    netOk = ligado;
    registrarEvento("ONLINE", ligado ? "HOTSPOT CONECTADO" : "HOTSPOT DESCONECTADO");
    if (ligado && !ntpIniciado) {
      configTime(FUSO_HORARIO_S, 0, "pool.ntp.org", "time.google.com");
      ntpIniciado = true;
    }
  }

  // Sem hotspot: tenta de novo a cada 60 s (sem insistir, para não atrapalhar a rede do ESP)
  if (!ligado && agora - tTentaWifi > 60000UL) {
    tTentaWifi = agora;
    WiFi.begin(HOTSPOT_SSID, HOTSPOT_SENHA);
  }

  if (!horaOk && time(nullptr) > 1700000000L) {
    horaOk = true;
    registrarEvento("ONLINE", "HORA SINCRONIZADA " + horaReal());
  }

  onlineAvisos();
  telegramProcessar();
}

// Campos extras do /dados (JSON)
String onlineJson() {
  int tg = !telegramConfigurado() ? 0 : (tgEstado == 2 ? 2 : 1);
  String j = ",\"net\":\"" + String(netOk ? 1 : 0) + "\"";
  j += ",\"hora\":\"" + (horaOk ? horaReal() : String("sem hora real")) + "\"";
  j += ",\"tg\":\"" + String(tg) + "\"";
  return j;
}

// Chamada no setup(): rota de teste e ligação ao hotspot
void iniciarOnline() {
  server.on("/online/teste", []() {
    if (!autenticado()) return;
    if (!telegramConfigurado()) {
      server.send(200, "text/plain", "Telegram nao configurado no codigo.");
      return;
    }
    telegramAvisar("Teste do sistema Casa Inteligente. " + marcaTempo());
    server.send(200, "text/plain", "Teste colocado na fila do Telegram.");
  });

  if (ONLINE_ATIVO && strlen(HOTSPOT_SSID) > 0) {
    WiFi.setAutoReconnect(false);
    tTentaWifi = millis();
    WiFi.begin(HOTSPOT_SSID, HOTSPOT_SENHA);
  }
}

// ======================================================
// BASE DE DADOS (HISTÓRICO DE EVENTOS) - LittleFS
// ======================================================
// Guarda os eventos num arquivo na memória flash do ESP.
// Cada linha do arquivo: boot;tempo;tipo;detalhe
//   boot  = número de vezes que o ESP foi ligado
//   tempo = hh:mm:ss desde que o ESP ligou (não há relógio nem internet)
//
// NA IDE: Ferramentas > Flash Size > escolha uma opção com FS,
// por exemplo "4MB (FS:2MB OTA:~1019KB)".
// Se não houver FS, o resto do sistema funciona igual, sem histórico.
//
// Páginas (pedem o mesmo usuário e senha):
//   /historico      -> tabela com os eventos
//   /historico.csv  -> baixar o histórico
//   /historico/limpar -> apagar o histórico
// ======================================================
bool autenticado();

bool fsOk = false;
unsigned long numeroBoot = 0;
const size_t TAMANHO_MAX_LOG = 16000;               // bytes por arquivo
const unsigned long INTERVALO_TEMP_LOG = 600000UL;  // temperatura a cada 10 min

// Últimos valores já registrados (para detectar mudanças)
String uPorta = "", uPir = "", uModo = "", uAlarme = "";
String uCooler = "", uAlerta = "";
bool uOnline = false;
bool uPerto = false;
unsigned long tUltimoPir = 0;
unsigned long tUltimaTemp = 0;

const char HIST_TOPO[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="pt">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Histórico</title>
<style>
body{font-family:Arial,sans-serif;background:#eee;margin:0;padding:12px}
h1{font-size:22px;text-align:center}
table{border-collapse:collapse;width:100%;max-width:520px;margin:10px auto;background:#fff;font-size:14px}
th,td{border:1px solid #ccc;padding:5px 7px;text-align:left}
th{background:#ddd}
p,small{display:block;text-align:center}
small{color:#555}
a{margin:0 8px}
</style>
</head>
<body>
<h1>Histórico de eventos</h1>
<p><a href="/">Voltar</a><a href="/historico.csv">Baixar</a><a href="#" onclick="if(confirm('Apagar todo o histórico?'))location='/historico/limpar';return false">Limpar</a></p>
<small>Boot = nº da ligação do ESP. Tempo = data e hora reais (com internet) ou hh:mm:ss desde que o ESP ligou.</small>
<table>
<tr><th>Boot</th><th>Tempo</th><th>Tipo</th><th>Detalhe</th></tr>
)=====";

String tempoDesdeLigar() {
  unsigned long s = millis() / 1000;
  char b[16];
  snprintf(b, sizeof(b), "%02lu:%02lu:%02lu", s / 3600, (s / 60) % 60, s % 60);
  return String(b);
}

// Acrescenta uma linha ao histórico
void registrarEvento(const char* tipo, const String& detalhe) {
  nuvemEnfileirar(tipo, detalhe);   // cópia na nuvem (Google Planilhas), se configurada
  if (!fsOk) return;

  String d = detalhe;
  d.replace(";", ",");
  d.replace("<", "");
  d.replace(">", "");

  File f = LittleFS.open("/log.txt", "a");
  if (!f) return;

  // Arquivo cheio: o atual vira "antigo" e começa um novo
  if (f.size() > TAMANHO_MAX_LOG) {
    f.close();
    LittleFS.remove("/log_old.txt");
    LittleFS.rename("/log.txt", "/log_old.txt");
    f = LittleFS.open("/log.txt", "a");
    if (!f) return;
  }

  f.print(numeroBoot);
  f.print(";");
  f.print(marcaTempo());   // hora real (se houver internet) ou tempo desde que ligou
  f.print(";");
  f.print(tipo);
  f.print(";");
  f.println(d);
  f.close();
}

// Envia as linhas de um arquivo como linhas da tabela
void enviarLinhasTabela(const char* caminho) {
  File f = LittleFS.open(caminho, "r");
  if (!f) return;

  while (f.available()) {
    String l = f.readStringUntil('\n');
    l.trim();
    if (l.length() == 0) continue;

    String linhaHtml = "<tr>";
    int ini = 0;
    for (int c = 0; c < 4; c++) {
      int p = (c < 3) ? l.indexOf(';', ini) : -1;
      String campo = (p >= 0) ? l.substring(ini, p) : l.substring(ini);
      linhaHtml += "<td>" + campo + "</td>";
      if (p < 0) break;
      ini = p + 1;
    }
    linhaHtml += "</tr>";
    server.sendContent(linhaHtml);
    yield();
  }
  f.close();
}

// Envia as linhas de um arquivo sem formatar (para baixar)
void enviarArquivoBruto(const char* caminho) {
  File f = LittleFS.open(caminho, "r");
  if (!f) return;

  while (f.available()) {
    String l = f.readStringUntil('\n');
    server.sendContent(l + "\n");
    yield();
  }
  f.close();
}

void paginaHistorico() {
  if (!autenticado()) return;

  if (!fsOk) {
    server.send(200, "text/plain",
                "Historico indisponivel: em Ferramentas > Flash Size, escolha uma opcao com FS.");
    return;
  }

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html", "");
  server.sendContent_P(HIST_TOPO);
  enviarLinhasTabela("/log_old.txt");
  enviarLinhasTabela("/log.txt");
  server.sendContent("</table><script>window.scrollTo(0,document.body.scrollHeight)</script></body></html>");
  server.sendContent("");
}

void baixarHistorico() {
  if (!autenticado()) return;

  if (!fsOk) {
    server.send(200, "text/plain", "Historico indisponivel.");
    return;
  }

  server.sendHeader("Content-Disposition", "attachment; filename=historico.csv");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv; charset=utf-8", "");
  server.sendContent("boot;tempo;tipo;detalhe\n");
  enviarArquivoBruto("/log_old.txt");
  enviarArquivoBruto("/log.txt");
  server.sendContent("");
}

void limparHistorico() {
  if (!autenticado()) return;

  if (fsOk) {
    LittleFS.remove("/log.txt");
    LittleFS.remove("/log_old.txt");
    registrarEvento("SISTEMA", "HISTORICO LIMPO");
  }
  server.sendHeader("Location", "/historico");
  server.send(303, "text/plain", "");
}

// Chamada uma vez no setup(): abre a memória e cria as páginas
void iniciarHistorico() {
  fsOk = LittleFS.begin();

  if (fsOk) {
    File f = LittleFS.open("/boot.txt", "r");
    if (f) {
      numeroBoot = f.parseInt();
      f.close();
    }
    numeroBoot++;
    f = LittleFS.open("/boot.txt", "w");
    if (f) {
      f.print(numeroBoot);
      f.close();
    }
    registrarEvento("SISTEMA", "LIGADO");
  }

  server.on("/historico", paginaHistorico);
  server.on("/historico.csv", baixarHistorico);
  server.on("/historico/limpar", limparHistorico);
}

// Chamada a cada volta do loop(): registra o que mudou
void registrarMudancas() {
  if (!fsOk) return;

  // Arduino respondendo ou sem sinal
  bool online = (ultimoDado != 0) && (millis() - ultimoDado < 6000);
  if (online != uOnline) {
    uOnline = online;
    registrarEvento("ARDUINO", online ? "CONECTADO" : "SEM SINAL");
  }
  if (!online) return;

  // Porta principal
  if (dPorta != uPorta) {
    uPorta = dPorta;
    registrarEvento("PORTA", dPorta == "1" ? "ABERTA" : "FECHADA");
  }

  // Modo automático / manual
  if (dModo != uModo) {
    uModo = dModo;
    registrarEvento("MODO", dModo);
  }

  // Alarme sonoro
  if (dAlarme != uAlarme) {
    uAlarme = dAlarme;
    registrarEvento("ALARME", dAlarme == "1" ? "ATIVO" : "SILENCIADO");
  }

  // Cooler
  if (dCooler != uCooler) {
    uCooler = dCooler;
    registrarEvento("COOLER", dCooler == "1" ? "LIGADO" : "DESLIGADO");
  }

  // Alerta de segurança (1 = porta, 2 = garagem, 4 = objeto parado)
  if (dAlerta != uAlerta) {
    uAlerta = dAlerta;
    String det = (dAlerta == "0") ? String("TERMINADO") : String("CODIGO ") + dAlerta;
    registrarEvento("ALERTA", det);
  }

  // Movimento (no máximo 1 registro por minuto)
  if (dPir != uPir) {
    uPir = dPir;
    if (dPir == "1" && (tUltimoPir == 0 || millis() - tUltimoPir > 60000UL)) {
      tUltimoPir = millis();
      registrarEvento("MOVIMENTO", "DETECTADO");
    }
  }

  // Objeto a menos de 50 cm da garagem
  float dist = dDist.toFloat();
  bool perto = (dist > 0 && dist <= 50.0);
  if (perto != uPerto) {
    uPerto = perto;
    registrarEvento("OBJETO", perto ? "PROXIMO DA GARAGEM" : "AFASTOU-SE");
  }

  // Temperatura e umidade a cada 10 minutos
  if ((tUltimaTemp == 0 || millis() - tUltimaTemp >= INTERVALO_TEMP_LOG) &&
      dTemp != "NAN" && dTemp != "--") {
    tUltimaTemp = millis();
    registrarEvento("TEMPERATURA", dTemp + " C / " + dHum + " %");
  }
}

// ======================================================
// PEDIDO DE ABERTURA
// ======================================================
// Guarda a hora do último pedido ABRIR (porta ou garagem) feito pela página.
// Assim, qualquer telemóvel com a página aberta diz "Bem-vindo a casa",
// mesmo que o pedido tenha vindo de outro aparelho.
unsigned long tPedidoPorta = 0, tPedidoGaragem = 0;

void registrarPedido(const char* comando) {
  if (!strcmp(comando, "ABRIR_PORTA")) tPedidoPorta = millis();
  if (!strcmp(comando, "ABRIR_GARAGEM")) tPedidoGaragem = millis();
}

// ======================================================
// IA LEVE (estatística no próprio ESP, sem internet)
// ======================================================
// O que ela faz:
// 1) Prevê a tendência da temperatura (regressão linear nos últimos 5 min)
//    e, se ela sobe depressa, baixa o limite de ligar o cooler no Arduino.
// 2) Detecta leituras suspeitas do DHT11 (fora de 0-50 C ou salto > 5 C).
// 3) Detecta falta de movimento e sugere poupar energia (a página fala).
// 4) Conta eventos e calcula mínimo, máximo e média da temperatura.
//
// Segurança: a IA NUNCA abre porta ou garagem. O limite que ela envia só é
// aceito pelo Arduino entre 24 e 32 C e volta a 28 C se a IA parar de falar.
// Só tem efeito com o Arduino em modo AUTO.
// ======================================================
bool iaAtiva = true;
const float LIMITE_BASE = 28.0;
float limiteEnviado = 28.0;
unsigned long tLimiteEnvio = 0;

const int N_AMOSTRAS = 30;            // 30 amostras x 10 s = 5 minutos
float amostras[N_AMOSTRAS];
int nAmostras = 0;
unsigned long tAmostra = 0;
float inclinacao = 0.0;               // °C por minuto
float previsao5 = NAN;                // temperatura prevista para daqui a 5 min

float ultValida = NAN;
int seqSuspeita = 0;
bool leituraSuspeita = false;
unsigned long nSuspeitas = 0;
unsigned long tLogSuspeita = 0;

unsigned long cMov = 0, cPorta = 0, cGaragem = 0, cAlertas = 0, cCooler = 0;
float tMin = NAN, tMax = NAN;
double tSoma = 0;
unsigned long nTemp = 0;
unsigned long tUltMov = 0;
unsigned long tInicioIA = 0;
unsigned long tResumoLog = 0;

unsigned long iaVisto = 0;
bool iaPrimeiro = true;
String iPir = "0", iPorta = "0", iGaragem = "0", iCooler = "0", iAlerta = "0";

void enviarLimite(float v) {
  Serial.print("LIMITE=");
  Serial.println(v, 1);
  limiteEnviado = v;
  tLimiteEnvio = millis();
}

// Guarda a amostra e recalcula a tendência
void iaAmostrar(float t) {
  if (nAmostras == N_AMOSTRAS) {
    for (int i = 1; i < N_AMOSTRAS; i++) amostras[i - 1] = amostras[i];
    nAmostras--;
  }
  amostras[nAmostras++] = t;

  if (nAmostras >= 12) {                       // pelo menos 2 minutos de dados
    float sx = 0, sy = 0, sxy = 0, sxx = 0;
    for (int i = 0; i < nAmostras; i++) {
      sx += i;
      sy += amostras[i];
      sxy += i * amostras[i];
      sxx += (float)i * i;
    }
    float den = nAmostras * sxx - sx * sx;
    float porAmostra = (nAmostras * sxy - sx * sy) / den;
    inclinacao = porAmostra * 6.0;             // 6 amostras por minuto
    previsao5 = t + inclinacao * 5.0;
  } else {
    inclinacao = 0.0;
    previsao5 = NAN;
  }
}

// Subida real: média das 6 últimas amostras menos a média das 6 primeiras.
// Evita reagir a um único degrau de 1 C do DHT11.
float iaSubida() {
  if (nAmostras < 12) return 0.0;
  float a = 0, b = 0;
  for (int i = 0; i < 6; i++) {
    a += amostras[i];
    b += amostras[nAmostras - 1 - i];
  }
  return (b - a) / 6.0;
}

String iaResumoTexto() {
  String s = "RESUMO mov=" + String(cMov) + " porta=" + String(cPorta) +
             " garagem=" + String(cGaragem) + " alertas=" + String(cAlertas) +
             " cooler=" + String(cCooler) + " suspeitas=" + String(nSuspeitas);
  if (nTemp > 0) {
    s += " tmin=" + String(tMin, 1) + " tmax=" + String(tMax, 1) +
         " tmed=" + String((float)(tSoma / nTemp), 1);
  }
  return s;
}

// Chamada a cada volta do loop(); só trabalha quando chega dado novo
void iaAtualizar() {
  if (ultimoDado == 0 || ultimoDado == iaVisto) return;
  iaVisto = ultimoDado;
  unsigned long agora = millis();

  // ---- contadores de eventos ----
  if (iaPrimeiro) {
    iPir = dPir; iPorta = dPorta; iGaragem = dGaragem; iCooler = dCooler; iAlerta = dAlerta;
    tInicioIA = agora;
    tResumoLog = agora;
    iaPrimeiro = false;
  } else {
    if (dPir == "1" && iPir != "1") cMov++;
    if (dPorta == "1" && iPorta != "1") cPorta++;
    if (dGaragem == "1" && iGaragem != "1") cGaragem++;
    if (dCooler == "1" && iCooler != "1") cCooler++;
    if (dAlerta != "0" && iAlerta == "0") cAlertas++;
    iPir = dPir; iPorta = dPorta; iGaragem = dGaragem; iCooler = dCooler; iAlerta = dAlerta;
  }
  if (dPir == "1") tUltMov = agora;

  // ---- leitura de temperatura: válida ou suspeita? ----
  bool valida = (dTemp != "NAN" && dTemp != "--");
  if (!valida) {
    leituraSuspeita = true;
  } else {
    float t = dTemp.toFloat();
    bool fora = (t < 0.0 || t > 50.0);
    bool salto = (!isnan(ultValida) && fabs(t - ultValida) > 5.0);

    if (fora || (salto && seqSuspeita < 3)) {
      if (seqSuspeita < 100) seqSuspeita++;
      leituraSuspeita = true;
      nSuspeitas++;
      if (tLogSuspeita == 0 || agora - tLogSuspeita > 60000UL) {
        tLogSuspeita = agora;
        registrarEvento("IA", "LEITURA SUSPEITA " + dTemp + " C");
      }
    } else {
      // aceita (um salto que se repete 3 vezes passa a ser a nova normalidade)
      seqSuspeita = 0;
      leituraSuspeita = false;
      ultValida = t;

      if (tAmostra == 0 || agora - tAmostra >= 10000UL) {
        tAmostra = agora;
        iaAmostrar(t);
        if (isnan(tMin) || t < tMin) tMin = t;
        if (isnan(tMax) || t > tMax) tMax = t;
        tSoma += t;
        nTemp++;
      }
    }
  }

  // ---- limite do cooler: antecipa se a temperatura sobe depressa ----
  float lim = LIMITE_BASE;
  if (!leituraSuspeita && nAmostras >= 12 && inclinacao > 0.3 && iaSubida() >= 1.5) {
    float ant = inclinacao * 3.0;
    if (ant > 3.0) ant = 3.0;
    lim = LIMITE_BASE - ant;
    lim = floor(lim * 2.0 + 0.5) / 2.0;        // passos de 0,5 C
  }

  if (iaAtiva) {
    if (fabs(lim - limiteEnviado) >= 0.5) {
      enviarLimite(lim);
      registrarEvento("IA", "LIMITE DO COOLER " + String(lim, 1) + " C (tendencia " +
                              String(inclinacao, 2) + " C/min)");
    } else if (agora - tLimiteEnvio > 30000UL) {
      enviarLimite(limiteEnviado);             // reenvia, para o Arduino saber que a IA está viva
    }
  }

  // ---- resumo no histórico, a cada hora ----
  if (agora - tResumoLog >= 3600000UL) {
    tResumoLog = agora;
    registrarEvento("IA", iaResumoTexto());
  }
}

// Campos extras do /dados (JSON)
String iaJson() {
  unsigned long base = tUltMov ? tUltMov : tInicioIA;
  unsigned long semMov = (millis() - base) / 60000UL;
  String pv = isnan(previsao5) ? String("--") : String(previsao5, 1);
  String mn = (nTemp > 0) ? String(tMin, 1) : String("--");
  String mx = (nTemp > 0) ? String(tMax, 1) : String("--");
  String md = (nTemp > 0) ? String((float)(tSoma / nTemp), 1) : String("--");

  String j = ",\"ia\":\"" + String(iaAtiva ? 1 : 0) + "\"";
  j += ",\"inc\":\"" + String(inclinacao, 2) + "\"";
  j += ",\"prev\":\"" + pv + "\"";
  j += ",\"limenv\":\"" + String(limiteEnviado, 1) + "\"";
  j += ",\"lim\":\"" + dLim + "\"";
  j += ",\"susp\":\"" + String(leituraSuspeita ? 1 : 0) + "\"";
  j += ",\"nsusp\":\"" + String(nSuspeitas) + "\"";
  j += ",\"cmov\":\"" + String(cMov) + "\"";
  j += ",\"cporta\":\"" + String(cPorta) + "\"";
  j += ",\"cgar\":\"" + String(cGaragem) + "\"";
  j += ",\"calerta\":\"" + String(cAlertas) + "\"";
  j += ",\"ccooler\":\"" + String(cCooler) + "\"";
  j += ",\"tmin\":\"" + mn + "\"";
  j += ",\"tmax\":\"" + mx + "\"";
  j += ",\"tmed\":\"" + md + "\"";
  j += ",\"semmov\":\"" + String(semMov) + "\"";
  j += ",\"luzes\":\"" + dLuzes + "\"";
  long pp = tPedidoPorta ? (long)((millis() - tPedidoPorta) / 1000UL) : -1;
  long pg = tPedidoGaragem ? (long)((millis() - tPedidoGaragem) / 1000UL) : -1;
  j += ",\"pp\":\"" + String(pp) + "\"";
  j += ",\"pg\":\"" + String(pg) + "\"";
  return j;
}

// Chamada no setup(): cria as rotas para ligar e desligar a IA
void iniciarIA() {
  server.on("/ia/on", []() {
    if (!autenticado()) return;
    iaAtiva = true;
    registrarEvento("IA", "ATIVADA");
    server.send(200, "text/plain", "IA ativada");
  });
  server.on("/ia/off", []() {
    if (!autenticado()) return;
    iaAtiva = false;
    registrarEvento("IA", "DESATIVADA");
    enviarLimite(LIMITE_BASE);                 // volta ao limite normal
    server.send(200, "text/plain", "IA desativada");
  });
}

// ======================================================
// NUVEM (OPCIONAL): GOOGLE PLANILHAS via Apps Script
// ======================================================
// Cada evento do histórico (comandos, porta, garagem, alertas, temperatura
// a cada 10 min, IA...) também é enviado para uma planilha do Google, em
// lotes, SEMPRE QUE o ESP tiver internet (modo online com hotspot).
// Sem internet, nada é enviado e o histórico local (LittleFS) continua igual.
//
// Como configurar:
//  1) Crie a planilha e o Apps Script (ficheiro apps_script_planilha.gs).
//  2) Cole abaixo o endereço do app da Web (termina em /exec) e a mesma chave.
//  3) Ponha ONLINE_ATIVO = true e preencha o hotspot (bloco MODO ONLINE).
//
// ATENÇÃO: o endereço e a chave funcionam como uma senha. NÃO os envie
// para o GitHub. As linhas pendentes (máx. 12) perdem-se se o ESP reiniciar.
// ======================================================
const char* GS_URL = "  https://script.google.com/macros/s/AKfycbwNw1qD03iLOGPl8KyzKAL5wphRTtBR0xgzA77pyxdBqH-2ABBZYukIxcL5Y_HIM7W_Og/exec";                              // https://script.google.com/macros/s/.../exec
const char* GS_CHAVE = "  DINAMADIESEBSIL_2026_2027";

const int NV_FILA = 12;
String nvFila[NV_FILA];
int nvN = 0;
unsigned long tNvUltimo = 0;
int nvTentativas = 0;
int nvEstado = 0;                    // 0 = ainda não enviou, 1 = ok, 2 = falha
unsigned long nvEnviados = 0;

bool nuvemConfigurada() {
  return strlen(GS_URL) > 30 && strncmp(GS_URL, "https://", 8) == 0;
}

String urlEncode(const String& s) {
  String r;
  const char* hex = "0123456789ABCDEF";
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      r += (char)c;
    } else {
      r += '%';
      r += hex[c >> 4];
      r += hex[c & 15];
    }
  }
  return r;
}

// Chamada por registrarEvento(): guarda a linha na fila (se cheia, descarta a mais antiga)
void nuvemEnfileirar(const char* tipo, const String& detalhe) {
  if (!nuvemConfigurada()) return;

  String d = detalhe;
  d.replace(";", ",");
  d.replace("|", "/");
  d.replace("\n", " ");
  if (d.length() > 100) d = d.substring(0, 100);

  String linhaNv = String(numeroBoot) + ";" + marcaTempo() + ";" + tipo + ";" + d;

  if (nvN == NV_FILA) {
    for (int i = 1; i < NV_FILA; i++) nvFila[i - 1] = nvFila[i];
    nvN--;
  }
  nvFila[nvN++] = linhaNv;
}

void nvRemover(int n) {
  if (n > nvN) n = nvN;
  for (int i = n; i < nvN; i++) nvFila[i - n] = nvFila[i];
  nvN -= n;
}

// Envia um lote de linhas (separadas por '|') ao Apps Script
bool nuvemEnviar(const String& lote) {
  if (!nuvemConfigurada() || WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure cli;
  cli.setInsecure();
  cli.setBufferSizes(1024, 512);

  HTTPClient http;
  String url = String(GS_URL) + "?chave=" + urlEncode(GS_CHAVE) + "&ev=" + urlEncode(lote);
  if (!http.begin(cli, url)) return false;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);   // o Apps Script responde com redirecionamento
  http.setTimeout(8000);
  int cod = http.GET();
  String resp = (cod == 200) ? http.getString() : String("");
  http.end();
  return cod == 200 && resp.startsWith("ok");   // o script responde "ok N"; chave errada = "chave invalida"
}

// Chamada a cada volta do loop(): um lote a cada 10 s (30 s após uma falha)
void nuvemProcessar() {
  if (!nuvemConfigurada() || nvN == 0 || WiFi.status() != WL_CONNECTED) return;
  unsigned long agora = millis();
  unsigned long espera = nvTentativas ? 30000UL : 10000UL;
  if (tNvUltimo != 0 && agora - tNvUltimo < espera) return;
  tNvUltimo = agora;

  String lote;
  int n = 0;
  while (n < nvN && lote.length() + nvFila[n].length() < 700) {
    if (n > 0) lote += "|";
    lote += nvFila[n];
    n++;
  }
  if (n == 0) return;

  if (nuvemEnviar(lote)) {
    nvRemover(n);
    nvTentativas = 0;
    nvEstado = 1;
    nvEnviados += n;
  } else {
    nvEstado = 2;
    if (++nvTentativas >= 3) {          // desiste deste lote após 3 falhas
      nvRemover(n);
      nvTentativas = 0;
    }
  }
}

// Campos extras do /dados (JSON)
String nuvemJson() {
  int nv = !nuvemConfigurada() ? 0 : (nvEstado == 2 ? 2 : 1);
  String j = ",\"nv\":\"" + String(nv) + "\"";
  j += ",\"nvn\":\"" + String(nvEnviados) + "\"";
  j += ",\"nvp\":\"" + String(nvN) + "\"";
  return j;
}

// Chamada no setup(): rota de teste
void iniciarNuvem() {
  server.on("/nuvem/teste", []() {
    if (!autenticado()) return;
    if (!nuvemConfigurada()) {
      server.send(200, "text/plain", "Nuvem nao configurada no codigo.");
      return;
    }
    nuvemEnfileirar("TESTE", "Teste manual da nuvem");
    server.send(200, "text/plain", "Teste colocado na fila da nuvem.");
  });
}

// ======================================================
// PÁGINA WEB (guardada na flash)
// ======================================================
const char PAGINA[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="pt">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Casa Inteligente</title>
<style>
body{font-family:Arial,sans-serif;text-align:center;background:#eee;margin:0;padding:12px}
h1{color:#222;font-size:24px}
h2{margin:18px 0 6px;font-size:18px}
button{width:44%;max-width:180px;height:52px;margin:5px;font-size:16px;border-radius:10px;border:1px solid #888;background:#fff}
button:active{background:#cde}
.card{background:#fff;border-radius:12px;padding:10px;margin:10px auto;max-width:420px;text-align:left}
.card div{display:flex;justify-content:space-between;padding:4px 0;border-bottom:1px solid #eee}
.card label{display:block;padding:6px 0;font-size:15px}
small{display:block;color:#555;margin:6px 0}
#msg{min-height:22px;color:#06c;margin-top:10px}
</style>
</head>
<body>
<h1>🏠 CASA INTELIGENTE</h1>

<div class="card">
<div><span>Arduino</span><b id="online">--</b></div>
<div><span>Temperatura</span><b id="temp">--</b></div>
<div><span>Umidade</span><b id="hum">--</b></div>
<div><span>Movimento</span><b id="pir">--</b></div>
<div><span>Porta</span><b id="porta">--</b></div>
<div><span>Garagem</span><b id="garagem">--</b></div>
<div><span>Distância</span><b id="dist">--</b></div>
<div><span>Cooler</span><b id="cooler">--</b></div>
<div><span>Alerta</span><b id="alerta">--</b></div>
<div><span>Modo</span><b id="modo">--</b></div>
<div><span>Alarme sonoro</span><b id="alarme">--</b></div>
</div>
<div id="msg"></div>

<h2>🔊 Voz</h2>
<button id="btnvoz" onclick="alternarVoz()">Ativar voz</button>
<button onclick="resumo()">Resumo falado</button>
<div class="card">
<label><input type="checkbox" id="o_seg" checked> Segurança (alertas)</label>
<label><input type="checkbox" id="o_conf" checked> Conforto (cooler, temperatura)</label>
<label><input type="checkbox" id="o_mov" checked> Movimento</label>
<label><input type="checkbox" id="o_bv" checked> Porta e garagem (boas-vindas)</label>
<label><input type="checkbox" id="o_cmd" checked> Confirmar comandos</label>
<label><input type="checkbox" id="o_ia" checked> IA (previsões e sugestões)</label>
</div>
<small>Deixe esta página aberta e o ecrã ligado para ouvir os avisos.</small>

<h2>🎤 Comando por voz</h2>
<div class="card">
<input id="vtxt" type="text" placeholder="Toque aqui e use o microfone do teclado" autocomplete="off" autocapitalize="off" autocorrect="off" spellcheck="false" oninput="vInput()" onkeydown="if(event.keyCode==13)enviarTexto()" style="width:100%;font-size:18px;padding:10px;box-sizing:border-box">
<label><input type="checkbox" id="o_auto" checked> Enviar sozinho quando eu parar de falar</label>
</div>
<button onclick="enviarTexto()">ENVIAR COMANDO</button>
<small>Toque no campo, toque no 🎤 do teclado e diga, por exemplo: "ligar a luz da sala", "desligar o quarto", "ligar todas as luzes", "ligar o cooler" ou "modo manual". Por segurança, a porta e a garagem não abrem por voz.</small>

<h2>🧠 Inteligência</h2>
<div class="card">
<div><span>IA</span><b id="ia">--</b></div>
<div><span>Tendência</span><b id="inc">--</b></div>
<div><span>Previsão (5 min)</span><b id="prev">--</b></div>
<div><span>Limite do cooler</span><b id="lim">--</b></div>
<div><span>Sensor de temperatura</span><b id="susp">--</b></div>
<div><span>Sem movimento</span><b id="semmov">--</b></div>
<div><span>Luzes ligadas</span><b id="luzes">--</b></div>
</div>
<div class="card" id="dica">Sem sugestões.</div>
<button onclick="cmd('/ia/on')">ATIVAR IA</button>
<button onclick="cmd('/ia/off')">DESATIVAR IA</button>
<button onclick="resumoIA()">Resumo da IA</button>
<div class="card">
<div><span>Movimentos</span><b id="cmov">--</b></div>
<div><span>Porta aberta</span><b id="cporta">--</b></div>
<div><span>Garagem aberta</span><b id="cgar">--</b></div>
<div><span>Alertas</span><b id="calerta">--</b></div>
<div><span>Cooler ligou</span><b id="ccooler">--</b></div>
<div><span>Temp. mín / máx / média</span><b id="tstat">--</b></div>
</div>
<small>Resumo desde que o ESP ligou.</small>

<h2>🌐 Online (opcional)</h2>
<div class="card">
<div><span>Internet</span><b id="net">--</b></div>
<div><span>Hora</span><b id="hora">--</b></div>
<div><span>Telegram</span><b id="tg">--</b></div>
<div><span>Planilha Google</span><b id="nv">--</b></div>
</div>
<button onclick="cmd('/online/teste')">TESTAR TELEGRAM</button>
<button onclick="cmd('/nuvem/teste')">TESTAR PLANILHA</button>

<h2>⚙️ Modo</h2>
<button onclick="cmd('/auto')">AUTOMÁTICO</button>
<button onclick="cmd('/manual')">MANUAL</button>

<h2>💡 Lâmpada da sala</h2>
<button onclick="cmd('/lampada1/on')">LIGAR</button>
<button onclick="cmd('/lampada1/off')">DESLIGAR</button>

<h2>💡 Lâmpada do quarto</h2>
<button onclick="cmd('/lampada2/on')">LIGAR</button>
<button onclick="cmd('/lampada2/off')">DESLIGAR</button>

<h2>💡 Lâmpada da cozinha</h2>
<button onclick="cmd('/lampada3/on')">LIGAR</button>
<button onclick="cmd('/lampada3/off')">DESLIGAR</button>

<h2>🌀 Cooler</h2>
<button onclick="cmd('/cooler/on')">LIGAR</button>
<button onclick="cmd('/cooler/off')">DESLIGAR</button>

<h2>🚪 Porta principal</h2>
<button onclick="cmd('/servo/abrir')">ABRIR</button>
<button onclick="cmd('/servo/fechar')">FECHAR</button>

<h2>🚗 Garagem</h2>
<button onclick="cmd('/garagem/abrir')">ABRIR</button>
<button onclick="cmd('/garagem/fechar')">FECHAR</button>

<h2>🔔 Alarme sonoro</h2>
<button onclick="cmd('/alarme/on')">ATIVAR</button>
<button onclick="cmd('/alarme/off')">SILENCIAR</button>

<script>
function $(i){return document.getElementById(i)}
var voz=false,prim=true,jaOn=false,u={},tf={},pedP=0,pedG=0,ultD=null;

function num(x){var n=parseFloat(x);return isNaN(n)?'':Math.round(n)}
function recente(v,s){var n=parseInt(v);return n>=0&&n<=s}

function melhorVoz(){
  var vs=window.speechSynthesis.getVoices(),pt=[],i;
  for(i=0;i<vs.length;i++){
    if(vs[i].lang&&vs[i].lang.toLowerCase().indexOf('pt')===0)pt.push(vs[i]);
  }
  for(i=0;i<pt.length;i++){if(pt[i].localService)return pt[i];}
  return pt.length?pt[0]:null;
}

// cat = categoria (liga/desliga na página); urg = interrompe a fala atual;
// gap = tempo mínimo (ms) entre dois avisos iguais
function falar(chave,texto,cat,urg,gap){
  if(!voz||!window.speechSynthesis)return;
  if(cat&&!$('o_'+cat).checked)return;
  var agora=Date.now();
  if(gap&&tf[chave]&&agora-tf[chave]<gap)return;
  tf[chave]=agora;
  var s=window.speechSynthesis;
  if(urg)s.cancel();
  var m=new SpeechSynthesisUtterance(texto);
  var v=melhorVoz();
  if(v){m.voice=v;m.lang=v.lang;}else{m.lang='pt-PT';}
  s.speak(m);
}

function alternarVoz(){
  if(!window.speechSynthesis){$('msg').textContent='Este navegador não tem voz.';return}
  voz=!voz;
  $('btnvoz').textContent=voz?'Voz ligada (desligar)':'Ativar voz';
  if(voz){falar('teste','Voz ativada.',null,true,0);}
  else{window.speechSynthesis.cancel();}
}

function resumo(){
  if(!ultD){return}
  var d=ultD;
  var t='Temperatura '+num(d.temp)+' graus. Humidade '+num(d.hum)+' por cento. ';
  t+='Porta '+(d.porta=='1'?'aberta':'fechada')+'. ';
  t+='Garagem '+(d.garagem=='1'?'aberta':'fechada')+'. ';
  t+='Cooler '+(d.cooler=='1'?'ligado':'desligado')+'. ';
  t+='Modo '+(d.modo=='AUTO'?'automático':'manual')+'.';
  var wasVoz=voz;
  if(!voz){voz=true;}
  falar('resumo',t,null,true,0);
  voz=wasVoz;
}

function anunciar(d){
  var al=parseInt(d.alerta)||0;

  // ligação com o Arduino
  if(!d.online){
    if(u.online&&jaOn)falar('on','Sistema sem comunicação com o Arduino.','seg',true,0);
    u.online=false;
    return;
  }
  if(!u.online&&jaOn)falar('on','Comunicação restabelecida.','seg',false,0);
  jaOn=true;
  u.online=true;

  // primeira leitura: só guarda o estado, não fala
  if(prim){
    u.porta=d.porta;u.garagem=d.garagem;u.pir=d.pir;u.cooler=d.cooler;u.alerta=al;
    u.tempAlta=parseFloat(d.temp)>=35;
    u.humAlta=parseFloat(d.hum)>=80;
    u.humBaixa=parseFloat(d.hum)>0&&parseFloat(d.hum)<=20;
    u.tempErro=(d.temp=='NAN');
    u.limBaixo=parseFloat(d.lim)<28;
    u.susp=(d.susp=='1');
    u.dica=!!dicaTexto(d);
    prim=false;
    return;
  }

  // segurança
  var novos=al&~u.alerta,ms=[];
  if(novos&1)ms.push('porta aberta sem autorização');
  if(novos&2)ms.push('garagem aberta sem autorização');
  if(novos&4)ms.push('objeto parado perto da garagem');
  if(ms.length)falar('alerta','Atenção. '+ms.join('. ')+'.','seg',true,0);
  if(u.alerta&&!al)falar('alertaFim','Alerta terminado.','seg',false,0);

  // porta
  if(d.porta!=u.porta){
    if(d.porta=='1'){
      if(!(al&1)){
        if(Date.now()-pedP<30000||recente(d.pp,32))falar('porta','Bem-vindo a casa.','bv',false,0);
        else falar('porta','Porta aberta.','bv',false,0);
      }
    }else{
      falar('porta','Porta fechada.','bv',false,0);
    }
  }

  // garagem
  if(d.garagem!=u.garagem){
    if(d.garagem=='1'){
      if(!(al&2)){
        if(Date.now()-pedG<30000||recente(d.pg,30))falar('gar','Garagem aberta. Bem-vindo a casa.','bv',false,0);
        else falar('gar','Garagem aberta.','bv',false,0);
      }
    }else{
      falar('gar','Garagem fechada.','bv',false,0);
    }
  }

  // movimento (no máximo 1 aviso por minuto)
  if(d.pir=='1'&&u.pir!='1')falar('mov','Movimento detetado.','mov',false,60000);

  // cooler
  if(d.cooler!=u.cooler){
    var tt=num(d.temp),aut=(d.modo=='AUTO');
    if(d.cooler=='1'){
      if(aut&&tt!=='')falar('cooler','Temperatura em '+tt+' graus. Cooler ligado.','conf',false,0);
      else falar('cooler','Cooler ligado.','conf',false,0);
    }else{
      if(aut)falar('cooler','Temperatura normalizada. Cooler desligado.','conf',false,0);
      else falar('cooler','Cooler desligado.','conf',false,0);
    }
  }

  // temperatura e humidade
  var ta=parseFloat(d.temp)>=35;
  if(ta&&!u.tempAlta)falar('tAlta','Temperatura elevada, '+num(d.temp)+' graus.','conf',false,300000);
  u.tempAlta=ta;
  var ha=parseFloat(d.hum)>=80;
  if(ha&&!u.humAlta)falar('hAlta','Humidade alta.','conf',false,600000);
  u.humAlta=ha;
  var hb=parseFloat(d.hum)>0&&parseFloat(d.hum)<=20;
  if(hb&&!u.humBaixa)falar('hBaixa','Humidade baixa.','conf',false,600000);
  u.humBaixa=hb;
  var te=(d.temp=='NAN');
  if(te&&!u.tempErro)falar('tErro','Falha no sensor de temperatura.','conf',false,300000);
  u.tempErro=te;

  // IA
  var lb=parseFloat(d.lim)<28;
  if(lb&&!u.limBaixo)falar('iaLim','Temperatura a subir depressa. O cooler vai ligar mais cedo.','ia',false,600000);
  u.limBaixo=lb;
  var sp=(d.susp=='1');
  if(sp&&!u.susp)falar('iaSusp','Leitura suspeita do sensor de temperatura.','ia',false,300000);
  u.susp=sp;
  var dt=dicaTexto(d);
  if(dt&&!u.dica)falar('iaDica',dt,'ia',false,1800000);
  u.dica=!!dt;

  u.porta=d.porta;u.garagem=d.garagem;u.pir=d.pir;u.cooler=d.cooler;u.alerta=al;
}

function dicaTexto(d){
  var sm=parseInt(d.semmov)||0,lz=parseInt(d.luzes)||0,it=[];
  if(sm>=10){
    if(lz&1)it.push('luz da sala');
    if(lz&2)it.push('luz do quarto');
    if(lz&4)it.push('luz da cozinha');
    if(d.cooler=='1')it.push('cooler');
  }
  return it.length?'Sem movimento há '+sm+' minutos. Considere desligar: '+it.join(', ')+'.':'';
}

function resumoIA(){
  if(!ultD){return}
  var d=ultD;
  var t='Desde que o sistema ligou: '+d.cmov+' movimentos, porta aberta '+d.cporta+' vezes, garagem aberta '+d.cgar+' vezes, '+d.calerta+' alertas e o cooler ligou '+d.ccooler+' vezes.';
  if(d.tmed!='--')t+=' Temperatura mínima '+num(d.tmin)+', máxima '+num(d.tmax)+' e média '+num(d.tmed)+' graus.';
  var w=voz;
  if(!voz){voz=true;}
  falar('resumoIA',t,null,true,0);
  voz=w;
}

// ---------- Comando por voz (texto do teclado) ----------
function norm(t){
  t=String(t).toLowerCase();
  var de='áàâãäéèêëíìîïóòôõöúùûüç',pa='aaaaaeeeeiiiiooooouuuuc',r='',i,k;
  for(i=0;i<t.length;i++){k=de.indexOf(t.charAt(i));r+=k>=0?pa.charAt(k):t.charAt(i);}
  return r.replace(/[^a-z0-9 ]/g,' ').replace(/\s+/g,' ').replace(/^ | $/g,'');
}

function interpretar(t){
  var w=' '+t+' ';
  function tem(l){for(var i=0;i<l.length;i++){if(w.indexOf(' '+l[i]+' ')>=0)return true}return false}

  if(tem(['porta','portas','garagem','garagens']))
    return {ok:false,msg:'Por segurança, a porta e a garagem não abrem por voz. Use os botões.'};

  if(tem(['modo'])){
    if(tem(['manual']))return {ok:true,rotas:['/manual'],msg:'Entendi: modo manual.'};
    if(tem(['automatico']))return {ok:true,rotas:['/auto'],msg:'Entendi: modo automático.'};
  }

  var off=tem(['desliga','desligar','desligue','apaga','apagar','apague']);
  var on=!off&&tem(['liga','ligar','ligue','acende','acender','acenda']);
  if(!on&&!off)return {ok:false,msg:'Não entendi. Diga, por exemplo: ligar a luz da sala.'};

  var luz=tem(['luz','luzes','lampada','lampadas','candeeiro','candeeiros','iluminacao']);
  var todas=tem(['todas','todos','tudo']);
  var alvos=[],nomes=[];
  if((todas&&(luz||tem(['tudo'])))||(tem(['sala'])&&tem(['quarto'])&&tem(['cozinha']))){
    alvos=['/lampada1','/lampada2','/lampada3'];nomes=['todas as luzes'];
  }else{
    if(tem(['sala','salas'])){alvos.push('/lampada1');nomes.push('sala');}
    if(tem(['quarto','quartos'])){alvos.push('/lampada2');nomes.push('quarto');}
    if(tem(['cozinha','cozinhas'])){alvos.push('/lampada3');nomes.push('cozinha');}
  }
  if(tem(['cooler','ventoinha','ventilador'])){alvos.push('/cooler');nomes.push('cooler');}
  if(!alvos.length)return {ok:false,msg:'Qual luz? Diga sala, quarto ou cozinha.'};

  if(ultD&&ultD.modo=='AUTO')
    return {ok:false,msg:'O modo automático está ativo. Diga "modo manual" primeiro.'};

  var rotas=[],i;
  for(i=0;i<alvos.length;i++)rotas.push(alvos[i]+(on?'/on':'/off'));
  return {ok:true,rotas:rotas,msg:'Entendi: '+(on?'ligar ':'desligar ')+nomes.join(', ')+'.'};
}

var vTimer=null;
function vInput(){
  if(!$('o_auto').checked)return;
  clearTimeout(vTimer);
  vTimer=setTimeout(enviarTexto,1500);
}

function enviarLista(l,i){
  if(i>=l.length)return;
  cmd(l[i]);
  setTimeout(function(){enviarLista(l,i+1)},500);
}

function enviarTexto(){
  clearTimeout(vTimer);
  var t=norm($('vtxt').value);
  if(!t)return;
  var r=interpretar(t);
  $('msg').textContent=r.msg;
  if(r.ok){
    $('vtxt').value='';
    enviarLista(r.rotas,0);
  }else{
    falar('cmdv',r.msg,'cmd',false,0);
  }
}

function cmd(p){
  if(p=='/servo/abrir')pedP=Date.now();
  if(p=='/garagem/abrir')pedG=Date.now();
  fetch(p).then(function(r){return r.text()})
    .then(function(t){$('msg').textContent=t;falar('cmd',t,'cmd',false,0);setTimeout(atualizar,600)})
    .catch(function(){$('msg').textContent='Sem conexão com a casa'});
}

function atualizar(){
  fetch('/dados').then(function(r){return r.json()}).then(function(d){
    $('online').textContent=d.online?'Conectado':'Sem sinal';
    $('temp').textContent=d.temp+' °C';
    $('hum').textContent=d.hum+' %';
    $('pir').textContent=d.pir=='1'?'Movimento':'Sem movimento';
    $('porta').textContent=d.porta=='1'?'Aberta':'Fechada';
    $('garagem').textContent=d.garagem=='1'?'Aberta':'Fechada';
    $('dist').textContent=d.dist+' cm';
    $('cooler').textContent=d.cooler=='1'?'Ligado':'Desligado';
    var al=parseInt(d.alerta)||0,tx=[];
    if(al&1)tx.push('Porta');
    if(al&2)tx.push('Garagem');
    if(al&4)tx.push('Objeto');
    $('alerta').textContent=tx.length?tx.join(', '):'Nenhum';
    $('modo').textContent=d.modo;
    $('alarme').textContent=d.alarme=='1'?'Ativo':'Silenciado';
    $('ia').textContent=d.ia=='1'?'Ativa':'Desativada';
    $('inc').textContent=d.inc+' °C/min';
    $('prev').textContent=d.prev=='--'?'--':d.prev+' °C';
    $('lim').textContent=d.lim+' °C (IA: '+d.limenv+')';
    $('susp').textContent=d.susp=='1'?'Suspeito':'Normal';
    $('semmov').textContent=d.semmov+' min';
    var lz=parseInt(d.luzes)||0,lt=[];
    if(lz&1)lt.push('Sala');
    if(lz&2)lt.push('Quarto');
    if(lz&4)lt.push('Cozinha');
    $('luzes').textContent=lt.length?lt.join(', '):'Nenhuma';
    var dc=dicaTexto(d);
    $('dica').textContent=dc?dc:'Sem sugestões.';
    $('cmov').textContent=d.cmov;
    $('cporta').textContent=d.cporta;
    $('cgar').textContent=d.cgar;
    $('calerta').textContent=d.calerta;
    $('ccooler').textContent=d.ccooler;
    $('tstat').textContent=d.tmin=='--'?'--':d.tmin+' / '+d.tmax+' / '+d.tmed;
    $('net').textContent=d.net=='1'?'Conectado':'Offline';
    $('hora').textContent=d.hora;
    $('tg').textContent=d.tg=='1'?'Ativo':(d.tg=='2'?'Falha':'Desligado');
    $('nv').textContent=d.nv=='0'?'Desligada':(d.nv=='2'?'Falha ('+d.nvp+' pendentes)':'Ativa ('+d.nvn+' enviados, '+d.nvp+' pendentes)');
    ultD=d;
    anunciar(d);
  }).catch(function(){$('online').textContent='Sem conexão'});
}

setInterval(atualizar,2000);
atualizar();
if(window.speechSynthesis){window.speechSynthesis.getVoices();}
</script>
</body>
</html>
)=====";

// ======================================================
// FUNÇÕES AUXILIARES
// ======================================================
void enviarComando(const char* comando) {
  Serial.println(comando);
}

void enviarEstadoGaragem() {
  enviarComando(garagemAberta ? "GARAGEM_ABERTA" : "GARAGEM_FECHADA");
}

bool autenticado() {
  if (server.authenticate(USUARIO, SENHA_WEB)) return true;
  server.requestAuthentication();
  return false;
}

// Cria uma rota que envia um comando ao Arduino
void rota(const char* caminho, const char* comando, const char* msg) {
  server.on(caminho, [=]() {
    if (!autenticado()) return;
    enviarComando(comando);
    registrarEvento("COMANDO", comando);  // base de dados
    registrarPedido(comando);
    server.send(200, "text/plain", msg);
  });
}

void enviarDadosJson() {
  if (!autenticado()) return;

  bool online = (ultimoDado != 0) && (millis() - ultimoDado < 6000);

  String j = "{\"online\":";
  j += online ? "true" : "false";
  j += ",\"temp\":\"" + dTemp + "\"";
  j += ",\"hum\":\"" + dHum + "\"";
  j += ",\"pir\":\"" + dPir + "\"";
  j += ",\"porta\":\"" + dPorta + "\"";
  j += ",\"garagem\":\"" + dGaragem + "\"";
  j += ",\"dist\":\"" + dDist + "\"";
  j += ",\"modo\":\"" + dModo + "\"";
  j += ",\"alarme\":\"" + dAlarme + "\"";
  j += ",\"cooler\":\"" + dCooler + "\"";
  j += ",\"alerta\":\"" + dAlerta + "\"";
  j += iaJson();   // campos da IA
  j += onlineJson();   // campos do modo online
  j += nuvemJson();    // campos da nuvem
  j += "}";

  server.send(200, "application/json", j);
}

// ======================================================
// RECEBER DADOS DO ARDUINO
// Formato: TEMP=27.5;HUM=60;PIR=0;PORTA=0;GARAGEM=0;DIST=120.0;MODO=AUTO;ALARME=1
// ======================================================
void processarLinha(char* s) {
  // Arduino acabou de ligar: reenviar o estado da garagem
  if (!strcmp(s, "ARDUINO_PRONTO")) {
    enviarEstadoGaragem();
    return;
  }
  if (!strchr(s, '=')) return;  // ignora lixo

  ultimoDado = millis();

  char* par = strtok(s, ";");
  while (par) {
    char* eq = strchr(par, '=');
    if (eq) {
      *eq = '\0';
      const char* k = par;
      const char* v = eq + 1;
      if (!strcmp(k, "TEMP")) dTemp = v;
      else if (!strcmp(k, "HUM")) dHum = v;
      else if (!strcmp(k, "PIR")) dPir = v;
      else if (!strcmp(k, "PORTA")) dPorta = v;
      else if (!strcmp(k, "GARAGEM")) dGaragem = v;
      else if (!strcmp(k, "DIST")) dDist = v;
      else if (!strcmp(k, "MODO")) dModo = v;
      else if (!strcmp(k, "ALARME")) dAlarme = v;
      else if (!strcmp(k, "COOLER")) dCooler = v;
      else if (!strcmp(k, "ALERTA")) dAlerta = v;
      else if (!strcmp(k, "LUZES")) dLuzes = v;
      else if (!strcmp(k, "LIM")) dLim = v;
    }
    par = strtok(NULL, ";");
  }
}

void lerArduino() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;

    if (c == '\n') {
      linha[idxLinha] = '\0';
      if (idxLinha > 0) processarLinha(linha);
      idxLinha = 0;
    } else if (idxLinha < sizeof(linha) - 1) {
      linha[idxLinha++] = c;
    } else {
      idxLinha = 0;  // linha longa demais: descarta
    }
  }
}

// ======================================================
// SENSOR MAGNÉTICO DA GARAGEM (debounce de 50 ms)
// Envia ao mudar e reenvia a cada 3 s (o Arduino recupera o estado
// se algum dos dois reiniciar).
// ======================================================
void lerGaragem() {
  bool leitura = (digitalRead(SENSOR_MAG_GARAGEM) == HIGH);

  if (leitura != leituraAnterior) {
    leituraAnterior = leitura;
    tMudanca = millis();
  }

  if (millis() - tMudanca > 50 && leitura != garagemAberta) {
    garagemAberta = leitura;
    registrarEvento("GARAGEM", leitura ? "ABERTA" : "FECHADA");  // base de dados
    enviarEstadoGaragem();
    tReenvio = millis();
  }

  if (millis() - tReenvio > 3000) {
    tReenvio = millis();
    enviarEstadoGaragem();
  }
}

// LED fixo = comunicando com o Arduino; piscando = sem sinal
void atualizarLed() {
  bool online = (ultimoDado != 0) && (millis() - ultimoDado < 6000);
  if (online) digitalWrite(LED_STATUS, HIGH);
  else digitalWrite(LED_STATUS, (millis() / 500) % 2);
}

// ======================================================
// SETUP
// ======================================================
void setup() {
  Serial.begin(9600);  // ESP <-> Arduino

  pinMode(LED_STATUS, OUTPUT);
  digitalWrite(LED_STATUS, LOW);
  pinMode(SENSOR_MAG_GARAGEM, INPUT_PULLUP);

  WiFi.persistent(false);
  WiFi.mode(ONLINE_ATIVO ? WIFI_AP_STA : WIFI_AP);   // AP + STA só se o modo online estiver ativo
  WiFi.softAP(ssid, password);

  server.on("/", []() {
    if (!autenticado()) return;
    server.send_P(200, "text/html", PAGINA);
  });

  server.on("/dados", enviarDadosJson);
  server.on("/status", enviarDadosJson);

  rota("/lampada1/on", "LIGA_SALA", "Lampada da sala ligada");
  rota("/lampada1/off", "DESLIGA_SALA", "Lampada da sala desligada");
  rota("/lampada2/on", "LIGA_QUARTO", "Lampada do quarto ligada");
  rota("/lampada2/off", "DESLIGA_QUARTO", "Lampada do quarto desligada");
  rota("/lampada3/on", "LIGA_COZINHA", "Lampada da cozinha ligada");
  rota("/lampada3/off", "DESLIGA_COZINHA", "Lampada da cozinha desligada");
  rota("/cooler/on", "LIGA_COOLER", "Cooler ligado");
  rota("/cooler/off", "DESLIGA_COOLER", "Cooler desligado");
  rota("/servo/abrir", "ABRIR_PORTA", "Porta principal aberta");
  rota("/servo/fechar", "FECHAR_PORTA", "Porta principal fechada");
  rota("/garagem/abrir", "ABRIR_GARAGEM", "Comando enviado: abrir garagem");
  rota("/garagem/fechar", "FECHAR_GARAGEM", "Comando enviado: fechar garagem");
  rota("/auto", "AUTO", "Modo automatico ativado");
  rota("/manual", "MANUAL", "Modo manual ativado");
  rota("/alarme/on", "ALARME_ON", "Alarme sonoro ativado");
  rota("/alarme/off", "ALARME_OFF", "Alarme sonoro silenciado");

  iniciarHistorico();  // base de dados (LittleFS)
  iniciarIA();         // IA leve
  iniciarOnline();     // modo online opcional (hotspot)
  iniciarNuvem();      // nuvem opcional (Google Planilhas)

  server.begin();
}

// ======================================================
// LOOP
// ======================================================
void loop() {
  server.handleClient();
  lerArduino();
  lerGaragem();
  atualizarLed();
  registrarMudancas();  // base de dados
  iaAtualizar();        // IA leve
  onlineAtualizar();    // modo online opcional
  nuvemProcessar();     // cópia na nuvem (opcional)
}