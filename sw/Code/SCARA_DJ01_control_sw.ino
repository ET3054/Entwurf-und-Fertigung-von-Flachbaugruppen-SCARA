/*
  Studienprojekt I - Entwicklung und Inbetriebnahme eines SCARA-Roboters

  SCARA_DJ01 - Steuerungssoftware (eigene Leiterplatte, TMC2209 per UART, sensorloses Homing)
  Hardware: ESPduino32 + eigene PCB + 4x TMC2209 (UART, DIAG) + NEMA 17 und 11 Schrittmotoren + MG90S Servo

  Libraries: FastAccelStepper (gin66), TMCStepper (teemuatlut), ESP32Servo
  Orientiert an: https://howtomechatronics.com/projects/scara-robot-how-to-build-your-own-arduino-based-robot/

  Homing: Motor 2 (Z) und Motor 1 (Basis) sensorlos per StallGuard.
          Motor 3 (Arm 1) und Motor 4 (Greifer) werden VOR DEM EINSCHALTEN manuell
          in Nullstellung gebracht (Arm gestreckt, Greifer parallel zur x-Achse).
*/
#include <FastAccelStepper.h>
#include <TMCStepper.h>
#include <ESP32Servo.h>
#include <BluetoothSerial.h>
#include <math.h>

//Pins der Leiterplatte (Index 0..3 = Motor 1..4)
#define EN_PIN   13   //Enable aller Treiber (LOW-aktiv)
#define UART_RX  16   //Serial2 RX (Treiber-UART)
#define UART_TX  17   //Serial2 TX
#define SRV_PIN   4   //PWM-Pin Greifer-Servo
const uint8_t STEP_PIN[4] = {23, 27, 32, 19};
const uint8_t DIR_PIN[4]  = {22, 14, 33, 18};
const uint8_t DIAG_PIN[4] = {36, 26, 35, 25};   //StallGuard-Ausgang (GPIO 35/36 sind Input-Only)
//Zählrichtung: bei vertauschter Drehrichtung einer Achse hier auf false setzen
const bool DIR_HIGH_UP[4] = {true, true, false, true};

//Treiber (TMC2209 per UART)
#define R_SENSE     0.11f   //Shunt-Widerstand der StepStick-Module in Ohm
#define MICROSTEPS  8
//Adresse = MS1 + 2*MS2; Motor 3: nur MS2 high -> 0b10 <unsicher>
TMC2209Stepper drv1(&Serial2, R_SENSE, 0b00);
TMC2209Stepper drv2(&Serial2, R_SENSE, 0b01);
TMC2209Stepper drv3(&Serial2, R_SENSE, 0b10);
TMC2209Stepper drv4(&Serial2, R_SENSE, 0b11);
TMC2209Stepper *Treiber[4] = {&drv1, &drv2, &drv3, &drv4};

//Motorströme (RMS in mA); beim Homing halber Betriebsstrom
const uint16_t STROM_BETRIEB[4] = {1200, 600, 750, 600};
const uint16_t STROM_HOMING[4]  = { 600, 300, 670, 300};

//StallGuard-Werte (aus dem Debug-Sketch). Motor 3 und 4: noch nicht ermittelt
const uint8_t  SG_WERT[4]   = {100, 30, 0, 0};            //SGTHRS, DIAG bei SG_RESULT <= 2*SGTHRS
const uint32_t SG_MIN_HZ[4] = {1200, 1200, 1200, 1200};   //StallGuard erst ab dieser Geschwindigkeit aktiv (TCOOLTHRS)
const uint32_t HOME_HZ[4]   = {1500, 1500, 1500, 1500};   //Geschwindigkeit der Anschlagfahrt
#define HOME_ACC          5000     //Beschleunigung der Anschlagfahrt
#define ARM_MS             400     //DIAG wird in der Anlaufphase ignoriert
const uint32_t HOME_TIMEOUT_MS[4] = {20000, 45000, 20000, 20000};  //Z braucht von ganz unten ca. 35 s
#define RUECK_ROT          500     //Rückzug zwischen Grob- und Feinanfahrt, Drehachsen (Schritte, ca. 37°)
#define RUECK_Z           1500     //Rückzug Z-Achse (Schritte, ca. 5,6 mm)
#define Z_TOP_STEPS      28000     //oberer Anschlag (180 mm) bis Referenzhöhe (85 mm): 95 mm * SPM 105 mm * SPMc
#define M1_MITTE_KORR        0     //Feinkorrektur der Basis-Nullstellung in Schritten (bei schiefem Arm anpassen)
#define GRENZ_ABSTAND       67     //Soft-Limit-Abstand zu den Anschlägen (ca. 5°)

//Kinematische Konstanten
#define L1     100.0  //Länge des erste Roboterarms in mm
#define L2     110.0  //Länge des zweiten Roboterarms in mm
#define SPD    13.3333  //Schritte pro Grad für alle rotatorischen Achsen (Gleichung und Berechnung s. Studienprojekt)
#define SPM   266.6667   //Schritte pro mm für die translatorische Achse (Gleichung und Berechnung s. Studienprojekt)
#define Z0     85.0 //Referenzhöhe des TCPs nach dem Homing in mm über dem Boden
#define WMAX  155.0 //maximaler Basiswinkel ±° (konstruktiv bedingt)

//Soft-Limits in Schritten (Motor 1 wird nach dem Homing durch die gemessenen Anschläge ersetzt)
long limMin[4] = {-2200, -22667, -1720, -2400};
long limMax[4] = { 2200,  22667,  1720,  2400};

// Demo-Sequenz (Pick-and-Place Ablauf)
const float DEMO[][4] = {
  // Start / Nullposition (Stapel steht am Anfang manuell bei 0, 210)
  {   0, 210, 85, 100}, // Nullposition
  {   0, 210, 45, 100}, // Auf Arbeitshöhe über den Stapel fahren

  // --- PHASE 1: Vom Stapel nehmen und verteilen (P1 -> P2 -> P3) ---
  // Oberstes Teil (Z=29) -> P1 (100, 160)
  {   0, 210, 29,  31},
  {   0, 210, 45,  31},
  { 100, 160, 45,  31},
  { 100, 160,  4, 100},
  { 100, 160, 45, 100},

  // Mittleres Teil (Z=19) -> P2 (-120, 120)
  {   0, 210, 45, 100},
  {   0, 210, 19,  31},
  {   0, 210, 45,  31},
  {-120, 120, 45,  31},
  {-120, 120,  4, 100},
  {-120, 120, 45, 100},

  // Unterstes Teil (Z=9) -> P3 (210, 0)
  {   0, 210, 45, 100},
  {   0, 210,  9,  31},
  {   0, 210, 45,  31},
  { 210,   0, 45,  31},
  { 210,   0,  4, 100},
  { 210,   0, 45, 100},

  // --- PHASE 2: In anderer Reihenfolge wieder aufstapeln (P1 -> P3 -> P2) ---
  // Von P1 (100, 160) -> Stapel unten (Z=10)
  { 100, 160, 45, 100},
  { 100, 160,  4,  31},
  { 100, 160, 45,  31},
  {   0, 210, 45,  31},
  {   0, 210, 10, 100},
  {   0, 210, 45, 100},

  // Von P3 (210, 0) -> Stapel mitte (Z=20)
  { 210,   0, 45, 100},
  { 210,   0,  4,  31},
  { 210,   0, 45,  31},
  {   0, 210, 45,  31},
  {   0, 210, 20, 100},
  {   0, 210, 45, 100},

  // Von P2 (-120, 120) -> Stapel oben (Z=30)
  {-120, 120, 45, 100},
  {-120, 120,  4,  31},
  {-120, 120, 45,  31},
  {   0, 210, 45,  31},
  {   0, 210, 30, 100},

  // Zurück zur Nullposition
  {   0, 210, 85, 100},
};
const int DEMO_N = 37;

//Objekt-Instanzierung
BluetoothSerial BT;
FastAccelStepperEngine eng = FastAccelStepperEngine();
FastAccelStepper *Motor1, *Motor2, *Motor3, *Motor4;
FastAccelStepper *Motor[4];   //Index 0..3 = Motor 1..4
Servo servoGripper;

//Speicherstruct für eingegeben Sequenzen über Bluetooth oder serielle Schnittstelle
struct Punkt
{ 
  float x; 
  float y; 
  float z; 
  int greiferWinkel; 
};
Punkt sequenz[50];  //Array zum vorprogrammieren, maximal 50 programmierbare Schritte
int sequenzAnzahl = 0; //Aktuelle Anzahl gespeicherter Schritte

//Globale Variablen
uint32_t spd = 12500, acc = 7500; //Standard Betriebsgeschwindigkeit und -beschleunigung in Hz (Rechnung s. Studienprojekt)
bool estop = false; //Not-Aus Flag (Deaktivieren des EN Pins - damit stoppen aller Motoren)
bool silent = false;  //Schaltet serielle Textausgaben silent
bool loopStop = false;  //Flag zum Abbrechen von Schleifen

//Ausgabefunktion sendet Text an seriellen Monitor und Bluetooth
void out(String s) 
{
  Serial.println(s);
  if (BT.connected()) BT.println(s);
}
//Setzt Geschwindigkeit und Beschleunigung für alle 4 Motoren
void setSpeeds() 
{
  Motor1->setSpeedInHz(spd); Motor1->setAcceleration(acc);
  Motor2->setSpeedInHz(spd*1.6); Motor2->setAcceleration(acc*1.6); //Die Z-Achse muss schneller Beschleunigung aufgrund 6mm pitch
  Motor3->setSpeedInHz(spd); Motor3->setAcceleration(acc);
  Motor4->setSpeedInHz(spd); Motor4->setAcceleration(acc);
}
//Sofortiger Stop aller Motoren auf der aktuellen Position
void stopAll() {
  Motor1->forceStopAndNewPosition(Motor1->getCurrentPosition());
  Motor2->forceStopAndNewPosition(Motor2->getCurrentPosition());
  Motor3->forceStopAndNewPosition(Motor3->getCurrentPosition());
  Motor4->forceStopAndNewPosition(Motor4->getCurrentPosition());
}
//Prüft auf "stop"-Befehl (USB/Bluetooth), wird in allen Warteschleifen aufgerufen
void pruefeStop()
{
  String cmd = "";
  if (Serial.available()) cmd = Serial.readStringUntil('\n');
  if (BT.available())     cmd = BT.readStringUntil('\n');
  cmd.trim();
  if (cmd == "stop") {
    stopAll();
    digitalWrite(EN_PIN, HIGH); //Motortreiber deaktivieren
    estop = true;
    out("Stop");
  }
}
//Blockiert bis Motoren Zielposition erreicht haben und prüft auf stop-Befehl
void waitAll() 
{
  while (Motor1->isRunning() || Motor2->isRunning() || Motor3->isRunning() || Motor4->isRunning()) {
    pruefeStop();
  }
}

//Konfiguration eines TMC2209 über UART (Strom, Mikroschritte, StealthChop, StallGuard)
void treiberKonfig(int i)
{
  TMC2209Stepper *d = Treiber[i];
  d->begin();
  d->pdn_disable(true);       //UART statt PDN-Pin
  d->mstep_reg_select(true);  //Mikroschritte per Register (MS1/MS2 sind jetzt Adress-Pins)
  d->I_scale_analog(false);   //Strom per UART statt VREF-Poti
  d->toff(4);
  d->blank_time(24);
  d->microsteps(MICROSTEPS);
  d->rms_current(STROM_BETRIEB[i]);
  d->en_spreadCycle(false);   //StealthChop (Voraussetzung für StallGuard4)
  d->pwm_autoscale(true);
  d->TPWMTHRS(0);
  d->TCOOLTHRS(12000000UL / (SG_MIN_HZ[i] * (256 / MICROSTEPS)));  //TSTEP bei SG_MIN_HZ, fCLK ca. 12 MHz
  d->SGTHRS(SG_WERT[i]);
}

//Sensorloses Homing
//Fährt Motor i in eine Richtung bis StallGuard auslöst (DIAG = HIGH)
bool anschlagFahren(int i, bool fwd)
{
  FastAccelStepper *m = Motor[i];
  m->setSpeedInHz(HOME_HZ[i]);
  m->setAcceleration(HOME_ACC);
  if (fwd) m->runForward();
  else m->runBackward();

  uint32_t start = millis();
  while (true)
  {
    pruefeStop();
    if (estop) return false;
    uint32_t t = millis() - start;
    if (t > ARM_MS && digitalRead(DIAG_PIN[i])) break;  //DIAG erst nach der Anlaufphase auswerten
    if (t > HOME_TIMEOUT_MS[i]) 
    {
      stopAll();
      out("Homing Timeout Motor " + String(i + 1));
      return false;
    }
  }
  m->forceStopAndNewPosition(m->getCurrentPosition());
  delay(100);
  return true;
}
//Relative Fahrt mit Homing-Geschwindigkeit (Rückzug vom Anschlag)
bool fahreRel(int i, long steps)
{
  FastAccelStepper *m = Motor[i];
  m->setSpeedInHz(HOME_HZ[i]);
  m->setAcceleration(HOME_ACC);
  m->move(steps);
  while (m->isRunning()) 
  {
    pruefeStop();
    if (estop) return false;
  }
  return true;
}
//Grobanfahrt, Rückzug, Feinanfahrt an einen Anschlag
bool anschlagGenau(int i, bool fwd, long rueck)
{
  if (!anschlagFahren(i, fwd)) return false;
  if (!fahreRel(i, fwd ? -rueck : rueck)) return false;
  return anschlagFahren(i, fwd);
}
//Sucht beide Anschläge einer Drehachse, setzt die Mitte als Nullposition und die Soft-Limits
bool mitteHomen(int i, long korr)
{
  if (!anschlagGenau(i, false, RUECK_ROT)) return false;   //negativer Anschlag
  long negPos = Motor[i]->getCurrentPosition();
  if (!anschlagGenau(i, true, RUECK_ROT)) return false;    //positiver Anschlag
  long posPos = Motor[i]->getCurrentPosition();

  long mitte = (negPos + posPos) / 2 + korr;
  Motor[i]->forceStopAndNewPosition(posPos - mitte);       //Mitte der Anschläge = 0
  limMin[i] = negPos - mitte + GRENZ_ABSTAND;
  limMax[i] = posPos - mitte - GRENZ_ABSTAND;
  out("M" + String(i + 1) + " Bereich: " + String((posPos - negPos) / SPD, 1) + " Grad, Limits "
      + String(limMin[i]) + " .. " + String(limMax[i]));
  return true;
}
//Abbruch: Motoren stoppen, Betriebsströme wieder setzen
void homingFehler()
{
  stopAll();
  for (int i = 0; i < 4; i++) Treiber[i]->rms_current(STROM_BETRIEB[i]);
  out("Homing abgebrochen");
}
//Referenzfahrt
void homing() 
{
  stopAll(); delay(200); setSpeeds();
  out("homing");

  //1. Z-Achse (Motor 2): nach oben (rückwärts) an den Anschlag, danach auf Referenzhöhe 85 mm
  Treiber[1]->rms_current(STROM_HOMING[1]);
  if (!anschlagGenau(1, false, RUECK_Z)) { homingFehler(); return; }
  Motor2->forceStopAndNewPosition(-Z_TOP_STEPS);   //oberer Anschlag = 180 mm, bei Abweichung Z_TOP_STEPS feintunen
  Treiber[1]->rms_current(STROM_BETRIEB[1]);
  setSpeeds();
  Motor2->moveTo(0);   //0 = 85 mm
  waitAll();
  if (estop) return;

  //2. Arm 1 (Motor 3) und Greifer (Motor 4): manuell ausgerichtet, Nullposition = Stellung beim Einschalten
  Motor3->moveTo(0);
  Motor4->moveTo(0);
  waitAll();
  if (estop) return;

  //3. Basis (Motor 1): beide Anschläge, Nullposition = Mitte (Arm gestreckt nach vorne)
  Treiber[0]->rms_current(STROM_HOMING[0]);
  if (!mitteHomen(0, M1_MITTE_KORR)) { homingFehler(); return; }
  Treiber[0]->rms_current(STROM_BETRIEB[0]);
  setSpeeds();
  Motor1->moveTo(0);
  waitAll();
  if (estop) return;

  /* SPÄTER: Arm 1 (Motor 3) sensorlos homen
     Vorher im Debug-Sketch SGTHRS / Geschwindigkeit ermitteln und oben in SG_WERT[2], SG_MIN_HZ[2], HOME_HZ[2] eintragen.
     Außerdem das manuelle "Motor3->moveTo(0);" in Schritt 2 entfernen.
  Treiber[2]->rms_current(STROM_HOMING[2]);
  if (!mitteHomen(2, 0)) { homingFehler(); return; }
  Treiber[2]->rms_current(STROM_BETRIEB[2]);
  setSpeeds();
  Motor3->moveTo(0);
  waitAll();
  */

  /* SPÄTER: Greifer (Motor 4) sensorlos homen, nur wenn die Mechanik zwei Anschläge hat <unsicher>
     Werte in SG_WERT[3], SG_MIN_HZ[3], HOME_HZ[3] eintragen und "Motor4->moveTo(0);" in Schritt 2 entfernen.
     Bei nur einem Anschlag stattdessen anschlagGenau(3, richtung, RUECK_ROT) nutzen und die Position
     mit Motor4->forceStopAndNewPosition(...) auf einen festen Schrittwert setzen (analog zur Z-Achse).
  Treiber[3]->rms_current(STROM_HOMING[3]);
  if (!mitteHomen(3, 0)) { homingFehler(); return; }
  Treiber[3]->rms_current(STROM_BETRIEB[3]);
  setSpeeds();
  Motor4->moveTo(0);
  waitAll();
  */

  setSpeeds(); 
  out("homing ok");
}

//Vorwärts Kinematik = Motorposition => kartesische Koordinaten
void fk()
{
  //Schritte zuerst in Winkel umrechnen
  float theta1 = Motor1->getCurrentPosition() / SPD + 90.0; //+90° Offset für mathematische Konvention
  float theta2 = Motor3->getCurrentPosition() / SPD;
  float zm     = Motor2->getCurrentPosition() / SPM;
  
  float theta1r = theta1 * 0.017453;  //Umrechnung in Bogenmaß
  float theta2r = theta2 * 0.017453;
  //Trigonometrische Berechnungen TCP
  float x = L1 * cos(theta1r) + L2 * cos(theta1r + theta2r);
  float y = L1 * sin(theta1r) + L2 * sin(theta1r + theta2r);
  float z = Z0 - zm; //Z-Höhe invers zur Spindel-Fahrt berechnet
  
  out("FK:"+ String(x, 1)+ "," + String(y, 1)+ "," + String(z, 1));
}

//Inverse Kinematik (IK)
bool ik(float tx, float ty, float tz) 
{
  //1. Erreichbarkeitsprüfung
  float dist = sqrt(tx*tx + ty*ty);
  if (dist > 210.0 || dist < 120.0) 
  {
    if (!silent) out("Punkt nicht im Arbeitsraum"); //Ziel außerhalb des physikalischen Radius
    return false; 
  }
  //2. Winkelprüfung
  float ang = atan2(tx, ty) * 57.2958;
  if (ang < -WMAX || ang > WMAX) 
  { 
    if (!silent) out("Winkel Error"); 
    return false; 
  }
  //Koordinaten-Transformation (X+=rechts, Y+=vorne) in mathematisch
  float mx = ty; 
  float my = -tx;
  //Berechnung des Cosinussatzes für das Ellenbogengelenk
  float c2 = (mx * mx + my * my - L1 * L1 - L2 * L2) / (2.0 * L1 * L2);
  if (c2 < -1.0) c2 = -1.0; //Kosinus wird auf Bereich -1;1 eingegrenzt
  if (c2 >  1.0) c2 =  1.0;
  float s2p = sqrt(1.0 - c2 * c2); //Positive Wurzel = "Ellenbogen oben" 
  //Berechnung der zwei mathematisch möglichen Lösungen "Ellenbogen oben","Ellenbogen unten"
  float theta1a = (atan2(my,mx) - atan2( L2*s2p, L1+L2*c2)) * 57.2958;
  float theta2a =  atan2( s2p, c2) * 57.2958;

  float theta1b = (atan2(my,mx) - atan2(-L2*s2p, L1+L2*c2)) * 57.2958;
  float theta2b =  atan2(-s2p, c2) * 57.2958;
  //Entscheidung für optimale Lösung mit geringster Basisdrehung
  float theta1 = 0;
  float theta2 = 0;
  bool loesungA_ok = (fabs(theta1a) <= WMAX);
  bool loesungB_ok = (fabs(theta1b) <= WMAX);

  if (loesungA_ok && loesungB_ok)
  {
    //Lösung mit dem kleineren Betrag
    if (fabs(theta1a) <= fabs(theta1b))
    {
      theta1 = theta1a;
      theta2 = theta2a;
    } else 
    {
      theta1 = theta1b;
      theta2 = theta2b;
    }
  } else if (loesungA_ok)
  {
    theta1 = theta1a;
    theta2 = theta2a;
  } else if (loesungB_ok)
  {
    theta1 = theta1b;
    theta2 = theta2b;
  } else {
    if (!silent) out("ik nicht möglich");
    return false;
  }
  //Greifer-Kompensation - Hält den Greifer immer parallel zur X-Achse
  float phi = +(theta1 + theta2);
  while (phi >  180.0) phi -= 360.0;
  while (phi < -180.0) phi += 360.0;
  //Umrechnung der berechneten Winkel/Höhen in Schritte für die Motoren
  long p1 = lround(theta1 * SPD);
  long p2 = lround((Z0 - tz) * SPM);
  long p3 = lround(theta2 * SPD);
  long p4 = lround(phi    * SPD);
  //Softwarebegrenzung der Motorschritte um mechanische Kollisionen zu vermeiden
  if (p1 < limMin[0] || p1 > limMax[0]) { if (!silent) out("Limit Motor1"); return false; }
  if (p2 < limMin[1] || p2 > limMax[1]) { if (!silent) out("Limit Motor2"); return false; }
  if (p3 < limMin[2] || p3 > limMax[2]) { if (!silent) out("Limit Motor3"); return false; }
  //Motoren bewegen zu Zielschritten
  Motor1->moveTo(p1); 
  Motor2->moveTo(p2); 
  Motor3->moveTo(p3);
  if (p4 >= limMin[3] && p4 <= limMax[3])
  {
    Motor4->moveTo(p4);
  }
  waitAll();
  if (!estop && !silent) 
  {
    out("Ok");
  }
  return !estop;
}

//Funktion zum Ausführen der Sequenz
void runSeq() {
  if (sequenzAnzahl == 0) { out("Sequenz leer"); return; }
  silent = true; //Serielle Ausgaben blockieren
  for (int i = 0; i < sequenzAnzahl && !estop && !loopStop; i++) 
  {
    ik(sequenz[i].x, sequenz[i].y, sequenz[i].z);
    if (sequenz[i].greiferWinkel >= 0) { 
      servoGripper.write(sequenz[i].greiferWinkel); 
      delay(500); 
    }
  }
  silent = false;
  if (!estop) out("Sequenz ok");
}
//Führt eingespeicherte Demo-Sequenz einmalig aus
void runDemo() {
  if (estop) return;
  silent = true;
  for (int i = 0; i < DEMO_N && !estop && !loopStop; i++)
  {
    ik(DEMO[i][0], DEMO[i][1], DEMO[i][2]);
    servoGripper.write((int)DEMO[i][3]); 
    delay(500);
  }
  silent = false;
  if (!estop) out("Demo ok");
}

//Hilfsfunktion zur Überprüfung von Loop-Abbrüchen
void loopIr() {
  String inc = "";
  if (Serial.available()) inc = Serial.readStringUntil('\n');
  if (BT.available())     inc = BT.readStringUntil('\n');
  inc.trim();
  if (inc == "stop")
  { 
    stopAll(); 
    digitalWrite(EN_PIN, HIGH); 
    estop = true; 
    out("Stop"); 
  }
  if (inc == "ls") 
  { 
    loopStop = true; 
    out("Loop Stop"); 
  }
}

//Parser (Befehlsverarbeitung)
void parse(String &c) 
{
  c.trim();
  if (c.length() == 0) return;
  //Globale Systembefehle
  if (c == "stop")   { stopAll(); digitalWrite(EN_PIN, HIGH); estop = true; loopStop = true; out("Stop"); return; }
  if (c == "enable") { estop = false; loopStop = false; digitalWrite(EN_PIN, LOW); setSpeeds(); out("Enable"); return; }
  if (estop) return; //Wenn Notaus aktiv alle weiteren Befehle blockieren

  //Standard-Einzelbefehle
  if (c == "ls")    { loopStop = true; out("Loop Stop"); return; }
  if (c == "h")     { homing();  return; }
  if (c == "fk")    { fk();      return; }
  if (c == "run")   { runSeq(); return; }
  if (c == "demo")  { loopStop = false; runDemo(); return; }
  if (c == "clear") { sequenzAnzahl = 0; out("Clear"); return; }
  if (c == "del")   { if (sequenzAnzahl > 0) sequenzAnzahl--; out(String(sequenzAnzahl)); return; }

  //Sequenz loopen
  if (c == "loop") 
  {
    loopStop = false; out("Loop");
    while (!estop && !loopStop)
    {
      runSeq();
      loopIr();
    }
    loopStop = false;
    return;
  }

  //Demo wiederholen
  if (c == "demoloop")
  {
    loopStop = false; out("Demo Loop");
    while (!estop && !loopStop)
    {
      runDemo();
      loopIr();
    }
    loopStop = false;
    return;
  }
  //Ausgabe der aktuellen Sequenzdaten
  if (c == "seq") 
  {
    for (int i = 0; i < sequenzAnzahl; i++) 
    {
      out(String(i + 1) + ":" + String(sequenz[i].x, 1) + "," + String(sequenz[i].y, 1) + "," + String(sequenz[i].z, 1) + "," + sequenz[i].greiferWinkel);
    }
    return;
  }

  //Befehle für Greifer und Geschwindigkeitprofile
  if (c.startsWith("gp ")) { servoGripper.write(constrain(c.substring(3).toInt(), 0, 180)); return; }
  if (c.startsWith("sp ")) { spd = c.substring(3).toInt(); setSpeeds(); out("SP:" + String(spd)); return; }
  if (c.startsWith("ac ")) { acc = c.substring(3).toInt(); setSpeeds(); out("AC:" + String(acc)); return; }

  //Direktfahrbefehle Achsen (Slider-Eingaben der SCARA Control App)
  if (c.startsWith("a1 ")) 
  {
    long t = lround(c.substring(3).toFloat() * SPD);
    if (t >= limMin[0] && t <= limMax[0]) { Motor1->moveTo(t); while(Motor1->isRunning()){} } return;
  }
  if (c.startsWith("a2 "))
  {
    long t = lround((Z0 - c.substring(3).toFloat()) * SPM);
    if (t >= limMin[1] && t <= limMax[1]) { Motor2->moveTo(t); while(Motor2->isRunning()){} } return;
  }
  if (c.startsWith("a3 ")) 
  {
    long t = lround(c.substring(3).toFloat() * SPD);
    if (t >= limMin[2] && t <= limMax[2]) { Motor3->moveTo(t); while(Motor3->isRunning()){} } return;
  }
  if (c.startsWith("a4 ")) 
  {
    long t = lround(c.substring(3).toFloat() * SPD);
    if (t >= limMin[3] && t <= limMax[3]) { Motor4->moveTo(t); while(Motor4->isRunning()){} } return;
  }

  //Direktbefehl Inverse Kinematik
  if (c.startsWith("ik "))
  {
    int a = c.indexOf(' ', 3);
    int b = c.indexOf(' ', a + 1);
    if (a > 0 && b > 0) {
      ik(c.substring(3, a).toFloat(), c.substring(a + 1, b).toFloat(), c.substring(b + 1).toFloat());
    }
    return;
  }

  //Punkt in Sequenzliste einfügen
  if (c.startsWith("sik")) 
  {
    if (sequenzAnzahl >= 50) { out("Sequenz voll"); return; }
    String p = c.startsWith("sikg ") ? c.substring(5) : c.substring(4);
    int a = p.indexOf(' ');
    int b = p.indexOf(' ', a + 1);
    int d = p.indexOf(' ', b + 1);
    
    if (a < 0|| b < 0) return;
    
    float x = p.substring(0, a).toFloat();
    float y = p.substring(a + 1, b).toFloat();
    float z; 
    int greiferWinkel = -1;
    
    if (d > 0) { 
      z = p.substring(b + 1, d).toFloat(); 
      greiferWinkel = constrain(p.substring(d + 1).toInt(), 0, 180); 
    } else { 
      z = p.substring(b + 1).toFloat(); 
    }
    
    sequenz[sequenzAnzahl++] = {x, y, z, greiferWinkel};
    out("S:" + String(sequenzAnzahl));
    return;
  }
}

void setup() 
{
  Serial.begin(115200);
  Serial.setTimeout(20);
  BT.begin("SCARA_DJ01"); //Bluetooth-Name
  BT.setTimeout(20);
  Serial2.begin(115200, SERIAL_8N1, UART_RX, UART_TX);  //UART zu den TMC2209

  //Treiber erst nach der Konfiguration freigeben
  pinMode(EN_PIN, OUTPUT); 
  digitalWrite(EN_PIN, HIGH);

  //FastAccelStepper engine starten, Pins zuweisen und Treiber konfigurieren
  eng.init();
  for (int i = 0; i < 4; i++)
  {
    pinMode(DIAG_PIN[i], INPUT);
    Motor[i] = eng.stepperConnectToPin(STEP_PIN[i]);
    Motor[i]->setDirectionPin(DIR_PIN[i], DIR_HIGH_UP[i]);
    treiberKonfig(i);
    if (Treiber[i]->version() != 0x21) out("Treiber " + String(i + 1) + " antwortet nicht (UART/Adresse pruefen)");
  }
  Motor1 = Motor[0]; Motor2 = Motor[1]; Motor3 = Motor[2]; Motor4 = Motor[3];
  setSpeeds();
  digitalWrite(EN_PIN, LOW);

  //Servo intialisieren mit min und max Pulsbreite
  servoGripper.attach(SRV_PIN, 600, 2500); 
  servoGripper.write(100);

  out("SCARA-DJ01 Bereit!");
}

void loop() 
//durchgehendes Prüfen ob Befehle reinkommen über USB oder Bluetooth
{
  if (Serial.available()) 
  { 
    String cmd = Serial.readStringUntil('\n'); 
    parse(cmd); 
  }
  if (BT.available()) 
  { 
    String cmd = BT.readStringUntil('\n');     
    parse(cmd); 
  }
}
