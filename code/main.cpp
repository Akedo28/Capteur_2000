// NextPM + BME280 : LED d'état + envoi au serveur AirCarto (fiche IUT-AMU-09).
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ModbusMaster.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>
#include <Adafruit_NeoPixel.h>
#include "esp_wpa2.h"


// ======================= RÉGLAGES =======================
// Identifiants directement ici : ne publiez jamais ce fichier tel quel.
#define GROUP_KEY "VOTRE_CLE_DE_GROUPE"   // clé fournie par l'enseignant (32 caractères)


struct Reseau {
  const char* ssid;
  const char* motDePasse;   // "" pour un réseau ouvert ; mot de passe ENT pour eduroam
  const char* identite;     // "" pour un Wi-Fi classique ; identifiant ENT pour un réseau Entreprise
};


// Essayés dans cet ordre, parmi ceux qui sont visibles. Ajoutez ou retirez des lignes.
const Reseau RESEAUX[] = {
  { "eduroam",         "MOT_DE_PASSE_ENT", "prenom.nom@etu.univ-amu.fr" },
  { "PARTAGE_1",       "MOT_DE_PASSE",     "" },
  { "PARTAGE_2",       "MOT_DE_PASSE",     "" },
};
const int NB_RESEAUX = sizeof(RESEAUX) / sizeof(RESEAUX[0]);


const char* URL = "http://api.aircarto.fr/iut-amu/push";   // http, pas https
#define SEND_PERIOD_MS 30000UL   // jamais moins de 10 000 (sinon erreur 429)
// ========================================================


#define I2C_SDA 21
#define I2C_SCL 22


#define LED_PIN 33
#define NUM_LEDS 2
#define LED_PM25 0   // LED 0 : pire niveau entre PM1 et PM2.5
#define LED_PM10 1   // LED 1 : PM10
#define BLINK_MS 300 // demi-période du clignotement (ms)


#define NEXTPM_RX 39
#define NEXTPM_TX 32
#define REG_STATUS 0x13
#define REG_PM1    0x38
#define REG_PM25   0x3A
#define REG_PM10   0x3C
#define STATUS_CRITICAL 0xAC


Adafruit_BME280 bme;
bool bmeOk = false;
Adafruit_NeoPixel strip(NUM_LEDS, LED_PIN, NEO_GRB + NEO_KHZ800);
HardwareSerial nextpmSerial(1);
ModbusMaster nextpm;
String deviceId;

// Dernière mesure NextPM (globale pour que loop() sache s'il faut clignoter en rouge)
bool  pmOk = false;
float pm1 = -1, pm25 = -1, pm10 = -1;

// true si le dernier envoi au serveur a réussi (réponse HTTP 2xx)
bool envoiOk = false;

const uint32_t BLEU  = Adafruit_NeoPixel::Color(0, 0, 255);
const uint32_t ROUGE = Adafruit_NeoPixel::Color(255, 0, 0);


// ---------------------- Seuils LED (µg/m³) ----------------------
const float SEUILS_PM1_PM25[5] = {10, 20, 25, 50, 75};
const float SEUILS_PM10[5]     = {20, 40, 50, 100, 150};


int niveau(float valeur, const float seuils[5]) {
  if (valeur < 0) return -1;
  for (int i = 0; i < 5; i++) if (valeur < seuils[i]) return i;
  return 5;
}


uint32_t couleurNiveau(int niv) {
  switch (niv) {
    case 0:  return strip.Color(0, 255, 0);      // vert
    case 1:
    case 2:  return strip.Color(255, 200, 0);    // jaune
    case 3:  return strip.Color(255, 80, 0);     // orange
    case 4:
    case 5:  return strip.Color(255, 0, 0);      // rouge
    default: return strip.Color(0, 0, 0);        // éteint
  }
}


// Affichage fixe des niveaux PM (si la mesure est bonne).
// Si le NextPM est en erreur, c'est loop() qui fait clignoter en rouge.
void majLeds() {
  if (!pmOk) {
    strip.clear();
  } else {
    int niv0 = max(niveau(pm1, SEUILS_PM1_PM25), niveau(pm25, SEUILS_PM1_PM25));
    strip.setPixelColor(LED_PM25, couleurNiveau(niv0));
    strip.setPixelColor(LED_PM10, couleurNiveau(niveau(pm10, SEUILS_PM10)));
  }
  strip.show();
}


// ---------------------- Clignotement ----------------------
// Allume ou éteint les deux LED selon l'horloge : à appeler souvent.
void clignoter(uint32_t couleur) {
  bool allume = (millis() / BLINK_MS) % 2 == 0;
  strip.fill(allume ? couleur : 0);
  strip.show();
}


// Remplace un delay(ms) : attend en faisant clignoter les LED.
void attendreEnClignotant(uint32_t couleur, unsigned long ms) {
  unsigned long t0 = millis();
  while (millis() - t0 < ms) {
    clignoter(couleur);
    delay(20);
  }
}


// ---------------------- Wi-Fi ----------------------
// Tente la connexion à un réseau précis (15 s maximum), LED bleues clignotantes.
bool connecterReseau(const Reseau &r) {
  Serial.print("Connexion a "); Serial.print(r.ssid);
  WiFi.disconnect();


  if (strlen(r.identite) > 0) {
    // Réseau WPA2 Entreprise (eduroam) : identifiant + mot de passe personnels
    esp_wifi_sta_wpa2_ent_set_identity((uint8_t*)r.identite, strlen(r.identite));
    esp_wifi_sta_wpa2_ent_set_username((uint8_t*)r.identite, strlen(r.identite));
    esp_wifi_sta_wpa2_ent_set_password((uint8_t*)r.motDePasse, strlen(r.motDePasse));
    esp_wifi_sta_wpa2_ent_enable();
    WiFi.begin(r.ssid);
  } else {
    esp_wifi_sta_wpa2_ent_disable();   // important si on vient d'eduroam
    if (strlen(r.motDePasse) > 0) WiFi.begin(r.ssid, r.motDePasse);
    else                          WiFi.begin(r.ssid);   // réseau ouvert
  }


  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    attendreEnClignotant(BLEU, 500);   // remplace delay(500)
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(" OK, IP : "); Serial.println(WiFi.localIP());
    return true;
  }
  // 1 = réseau introuvable, 4 = échec (souvent mauvais mot de passe), 6 = déconnecté
  Serial.print(" echec (statut "); Serial.print(WiFi.status()); Serial.println(")");
  return false;
}


// ---------------------- Scanner Wi-Fi (diagnostic) ----------------------
const char* typeSecurite(wifi_auth_mode_t t) {
  switch (t) {
    case WIFI_AUTH_OPEN:            return "ouvert";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-Entreprise";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    default:                        return "autre";
  }
}


// Affiche les n réseaux du dernier scan. Le nom entre [ ] doit être
// EXACTEMENT celui écrit dans RESEAUX[] (majuscules, espaces, apostrophes).
void afficherScan(int n) {
  if (n <= 0) {
    Serial.println("Aucun reseau trouve (l'ESP32 ne voit que le 2,4 GHz).");
    return;
  }
  Serial.printf("%d reseau(x) trouve(s) :\n", n);
  Serial.println(" N°  | Nom (SSID) entre crochets          | Signal   | Canal | Securite");
  Serial.println("-----+------------------------------------+----------+-------+----------------");
  for (int i = 0; i < n; i++) {
    String nom = WiFi.SSID(i);
    if (nom.length() == 0) nom = "(reseau masque)";
    Serial.printf(" %-3d | [%s]%*s | %4d dBm | %5d | %s\n",
                  i + 1,
                  nom.c_str(),
                  max(0, 32 - (int)nom.length()), "",
                  WiFi.RSSI(i),
                  WiFi.channel(i),
                  typeSecurite(WiFi.encryptionType(i)));
  }
}


// Se (re)connecte au premier réseau connu qui est visible. Renvoie true si connecté.
bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;


  Serial.println("Recherche des reseaux Wi-Fi...");
  // Scan asynchrone : on peut faire clignoter les LED pendant qu'il tourne
  // IMPORTANT : arrêter toute tentative de connexion en cours avant de scanner.
  // Sinon l'ESP32 est occupé à se reconnecter et le scan échoue (0 réseau).
  WiFi.disconnect();
  delay(100);

  // Scan SYNCHRONE, exactement comme le programme de test qui marche.
  // Il bloque 2 à 4 s : pendant ce temps les LED restent bleues fixes.
  strip.fill(BLEU);
  strip.show();
  int n = WiFi.scanNetworks();
  if (n < 0) {
    Serial.print("Le scan a echoue (code "); Serial.print(n); Serial.println(")");
    n = 0;
  }

  afficherScan(n);   // tableau de tous les réseaux visibles


  bool connecte = false;
  for (int i = 0; i < NB_RESEAUX && !connecte; i++) {
    bool visible = false;
    for (int j = 0; j < n; j++) {
      if (WiFi.SSID(j) == RESEAUX[i].ssid) { visible = true; break; }
    }
    if (!visible) continue;
    connecte = connecterReseau(RESEAUX[i]);
  }
  WiFi.scanDelete();
  if (!connecte) Serial.println("Aucun reseau connu disponible (nouvel essai au prochain cycle)");

  majLeds();   // fin de la recherche : on réaffiche l'état normal des LED
  return connecte;
}


// ---------------------- NextPM ----------------------
float readPM(uint16_t reg) {
  if (nextpm.readHoldingRegisters(reg, 2) != nextpm.ku8MBSuccess) return -1;
  uint32_t raw = ((uint32_t)nextpm.getResponseBuffer(1) << 16) | nextpm.getResponseBuffer(0);
  return raw / 1000.0;
}


bool lireNextPM(float &pm1, float &pm25, float &pm10) {
  uint8_t result = nextpm.readHoldingRegisters(REG_STATUS, 1);
  if (result != nextpm.ku8MBSuccess) {
    Serial.print("NextPM : pas de reponse (erreur Modbus 0x");
    Serial.print(result, HEX); Serial.println(")");
    return false;
  }
  uint8_t status = nextpm.getResponseBuffer(0) & 0xFF;
  if (status & STATUS_CRITICAL) {
    Serial.print("NextPM : mesure non fiable (etat "); Serial.print(status); Serial.println(")");
    return false;
  }
  pm1  = readPM(REG_PM1);
  pm25 = readPM(REG_PM25);
  pm10 = readPM(REG_PM10);
  return true;
}


// ---------------------- JSON ----------------------
// Ajoute le champ seulement si la valeur est lue (pas nan) et dans les bornes
// du serveur : un seul champ hors bornes ferait refuser toute la requête (400).
void ajouter(JsonDocument &doc, const char* nom, float v, float mini, float maxi) {
  if (!isnan(v) && v >= mini && v <= maxi) {
    doc[nom] = v;
  } else {
    Serial.print("Champ omis : "); Serial.println(nom);
  }
}


String construireJson() {
  JsonDocument doc;
  doc["device_id"] = deviceId;


  if (pmOk) {
    ajouter(doc, "pm1",  pm1,  0, 1000);
    ajouter(doc, "pm25", pm25, 0, 1000);
    ajouter(doc, "pm10", pm10, 0, 1000);
  }
  if (bmeOk) {
    ajouter(doc, "temp",     bme.readTemperature(),         -40, 85);
    ajouter(doc, "hum",      bme.readHumidity(),              0, 100);
    ajouter(doc, "pressure", bme.readPressure() / 100.0F,   300, 1100);   // hPa
  }
  doc["uptime"] = (unsigned long)(millis() / 1000);
  doc["rssi"]   = WiFi.RSSI();
  doc["heap"]   = ESP.getFreeHeap();


  String json;
  serializeJson(doc, json);
  return json;
}


// ---------------------- Envoi ----------------------
// Renvoie true si le serveur a accepté les données (code 2xx).
bool envoyer(const String &json) {
  Serial.print("Envoi : "); Serial.println(json);


  HTTPClient http;
  http.setTimeout(10000);
  http.begin(URL);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Group-Key", GROUP_KEY);


  int code = http.POST(json);
  if (code > 0) {
    Serial.print("Reponse HTTP "); Serial.println(code);
    Serial.println(http.getString());
  } else {
    Serial.print("Echec de l'envoi : "); Serial.println(http.errorToString(code));
  }
  http.end();
  return code >= 200 && code < 300;
}


// Un cycle complet : mesure, LED, Wi-Fi, envoi.
void mesurerEtEnvoyer() {
  pm1 = pm25 = pm10 = -1;
  pmOk = lireNextPM(pm1, pm25, pm10);
  majLeds();


  if (!ensureWifi()) {
    Serial.println("Pas de Wi-Fi : mesure perdue, on reessaie au prochain cycle");
    envoiOk = false;
    return;
  }


  envoiOk = envoyer(construireJson());
  majLeds();   // si l'envoi a réussi, on repasse à l'affichage normal
  Serial.println("--------------------------------");
}


// ---------------------- setup / loop ----------------------
void setup() {
  Serial.begin(115200);
  delay(1000);


  strip.begin();
  strip.setBrightness(50);
  strip.show();


  nextpmSerial.begin(115200, SERIAL_8E1, NEXTPM_RX, NEXTPM_TX);   // 8E1 : parité paire
  nextpm.begin(1, nextpmSerial);


  Wire.begin(I2C_SDA, I2C_SCL);
  bmeOk = bme.begin(0x76, &Wire) || bme.begin(0x77, &Wire);
  Serial.println(bmeOk ? "BME280 OK" : "BME280 introuvable (champs omis)");


  WiFi.persistent(false);           // ne pas réutiliser un Wi-Fi mémorisé par un ancien programme
  WiFi.mode(WIFI_STA);              // AVANT macAddress(), sinon la MAC vaut 0
  WiFi.disconnect();                // pas de connexion automatique au démarrage
  delay(100);
  deviceId = WiFi.macAddress();     // "A4:CF:12:34:56:78", envoyé tel quel
  Serial.print("device_id : "); Serial.println(deviceId);


  ensureWifi();                     // LED bleues clignotantes pendant la recherche
}


void loop() {
  static unsigned long dernierEnvoi = 0;
  unsigned long periode = max(SEND_PERIOD_MS, 10000UL);   // garde-fou : 10 s minimum

  if (dernierEnvoi == 0 || millis() - dernierEnvoi >= periode) {
    dernierEnvoi = millis();
    mesurerEtEnvoyer();
  }

  // Entre deux cycles :
  //  - données non envoyées (pas de Wi-Fi ou envoi refusé) -> bleu clignotant
  //  - sinon, NextPM en erreur                               -> rouge clignotant
  //  - sinon, affichage normal des niveaux PM (déjà fait par majLeds)
  if (!envoiOk || WiFi.status() != WL_CONNECTED) clignoter(BLEU);
  else if (!pmOk)                                clignoter(ROUGE);
  delay(20);
}