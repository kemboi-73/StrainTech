/*
  StrainTech wearable v6: standalone menu, on-device graphs, saved sessions,
  fatigue/strain risk screen. Buzzer is silent until the 5th jump, then a long rapid alarm (3 jumps).

  Libraries (Library Manager): Adafruit GFX Library, Adafruit ST7789 Library, PubSubClient.
  Board: "ESP32 Dev Module".

  Wiring
    MPU6050  VCC->3V3  GND->GND  SDA->GPIO21  SCL->GPIO22
    ST7789   VCC->3V3  GND->GND  SCL->GPIO18  SDA->GPIO23
             CS->GPIO5  DC->GPIO16  RST->GPIO17
    Button   GPIO27 -> button -> GND  (internal pull-up)
    Buzzer   GPIO25 (+) ; (-) -> GND  (active buzzer)
    LED      GPIO26 -> 220 ohm -> LED long leg ; short leg -> GND (optional)

  One-button controls
    Tap         = next item / change view
    Hold 0.7 s  = select / start-stop session
*/
#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <SPI.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>

// ---- CONFIG ----
const char* WIFI_SSID  = "mike";
const char* WIFI_PASS  = "12345678";
const char* MQTT_HOST  = "broker.hivemq.com";
const char* ATHLETE_ID = "athlete01";
const float STEP_MIN = 11.0, STEP_OVER_AVG = 1.0, IMPACT = 30.0, FREEFALL = 3.0;
const int   CAUTION_SEC    = 0;       // 0 = off (no timed buzz)
const int   JUMP_STRAIN_AT = 3;       // jumps before the strain alarm
const unsigned long ALARM_MS = 10000; // how long the strain alarm beeps (ms)

#define TFT_CS   5
#define TFT_DC  16
#define TFT_RST 17
#define BTN     27
#define BUZ     25
#define LED     26
#define MPU_ADDR 0x68
#define MAX_SESS 10
#define HOLD_MS  700

// colours
#define RGB565(r,g,b) ((uint16_t)((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3)))
const uint16_t C_BG   = 0x0000,
               C_HEAD = RGB565( 16, 40, 80),
               C_ROW  = RGB565( 28, 34, 44),
               C_SEL  = RGB565(  0,110,200),
               C_DIM  = RGB565(140,150,160),
               C_GRID = RGB565( 48, 56, 66),
               C_LINE = RGB565( 80,220,160),
               C_GRN  = RGB565( 30,180, 80),
               C_AMB  = RGB565(220,150,  0),
               C_RED  = RGB565(200, 30, 30);

Adafruit_ST7789  tft(TFT_CS, TFT_DC, TFT_RST);
GFXcanvas16      gcv(220, 90);
WiFiClient       net;
PubSubClient     mqtt(net);
Preferences      prefs;
String           topic;

// ---- saved session struct ----
struct Session {
  uint32_t dur;
  uint16_t steps, jumps, best, impacts, avgCad;
  uint8_t  riskPeak;          // 0 green 1 amber 2 red
  uint8_t  tn;
  uint8_t  trace[40];         // cadence trace
  uint8_t  impTrace[40];      // impact trace (scaled)
};
Session hist[MAX_SESS];
int histN = 0;

// ---- live buffers ----
uint8_t cadLog[3600]; int logN   = 0;
uint8_t impLog[3600]; int impLogN= 0;
uint8_t live[60];     int liveN  = 0;
uint8_t impLive[60];  int impLiveN = 0;

bool soundOn = true, onlineOn = true;
volatile int netState = 0;   // 0 off 1 wifi 2 broker 3 online

// ---- session state ----
bool running = false;
unsigned long t0=0, lastDur=0, lastStep=0, lastImp=0, ffStart=0, lastLog=0;
unsigned long stepTimes[8];
int   stepN=0, steps=0, jumps=0, impacts=0;
float best=0, lp=9.8;
float peakImpFirst=0, peakImpLast=0;
int   firstTenCount=0;
float jumpFirst=0, jumpLast=0;
int   jumpCount=0;
unsigned long stepIntervals[20]; int siN=0;

// ---- risk state ----
int   riskLevel = 0;   // 0 green 1 amber 2 red
char  riskReason[40]  = "Normal load";
bool  riskAlerted     = false;
bool  cautionFlag     = false;   // set by the 5-second caution
bool  jumpStrain      = false;   // set when JUMP_STRAIN_AT jumps reached
unsigned long alarmEnd = 0;      // strain alarm end time (0 = not sounding)

// ---- UI state ----
enum Screen { S_MENU, S_LIVE, S_GRAPH, S_RISK, S_HIST, S_DETAIL, S_SET };
Screen scr = S_MENU;
bool redraw=true, clearArmed=false;
unsigned long armTime=0;
int menuSel=0, histSel=0, histTop=0, setSel=0, detailIdx=0;
const char* MENU_ITEMS[] = { "Live session", "History", "Settings" };
#define MENU_N 3

// ============================================================
//  MPU6050 direct registers (clone-safe)
// ============================================================
void mpuWrite(byte reg, byte val) {
  Wire.beginTransmission(MPU_ADDR); Wire.write(reg); Wire.write(val); Wire.endTransmission();
}
bool mpuInit() {
  Wire.beginTransmission(MPU_ADDR);
  if (Wire.endTransmission() != 0) return false;
  mpuWrite(0x6B, 0x00); delay(100);
  mpuWrite(0x1C, 0x18);
  mpuWrite(0x1A, 0x03);
  return true;
}
bool readAccelMag(float &m) {
  Wire.beginTransmission(MPU_ADDR); Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)MPU_ADDR,(uint8_t)6) != 6) return false;
  int16_t raw[3];
  for (int i=0;i<3;i++){int hi=Wire.read();int lo=Wire.read();raw[i]=(int16_t)((hi<<8)|lo);}
  const float k=9.80665f/2048.0f;
  float x=raw[0]*k, y=raw[1]*k, z=raw[2]*k;
  m=sqrt(x*x+y*y+z*z); return true;
}

// ============================================================
//  Helpers
// ============================================================
void beep(int ms){ if(!soundOn)return; digitalWrite(BUZ,HIGH); delay(ms); digitalWrite(BUZ,LOW); }
void beepPattern(int n, int on, int off){ for(int i=0;i<n;i++){beep(on);if(i<n-1)delay(off);} }

int cadence(){
  if(stepN<3||millis()-lastStep>3000) return 0;
  int n=min(stepN,8);
  unsigned long first=stepTimes[(stepN-n)%8], last=stepTimes[(stepN-1)%8];
  if(last<=first) return 0;
  return (int)((n-1)*60000.0/(last-first));
}

float cadIrregularity(){
  if(siN<4) return 0;
  int n=min(siN,20);
  float sum=0;
  for(int i=0;i<n;i++) sum+=stepIntervals[i];
  float mean=sum/n, var=0;
  for(int i=0;i<n;i++){ float d=stepIntervals[i]-mean; var+=d*d; }
  return sqrt(var/n);
}

// 0 = nothing  1 = tap  2 = hold(HOLD_MS)
int pollButton(){
  static bool down=false,holdFired=false,lastRaw=HIGH;
  static unsigned long tDown=0,lastChange=0;
  bool raw=digitalRead(BTN);
  unsigned long now=millis();
  if(raw!=lastRaw){lastChange=now;lastRaw=raw;}
  if(now-lastChange<30) return 0;
  bool pressed=(raw==LOW);
  if(pressed&&!down){down=true;tDown=now;holdFired=false;}
  else if(pressed&&down){
    if(!holdFired&&now-tDown>=HOLD_MS){holdFired=true;return 2;}
  }
  else if(!pressed&&down){
    down=false;
    if(!holdFired) return 1;
  }
  return 0;
}

// ============================================================
//  Risk calculation
// ============================================================
void calcRisk(){
  int score=0;
  strcpy(riskReason,"Normal load");

  // 0. 5-second caution
  if(cautionFlag){ score+=1; strcpy(riskReason,"5 sec caution"); }

  // 1. Jump height drop
  if(jumpCount>=4 && jumpFirst>5){
    float drop=(jumpFirst-jumpLast)/jumpFirst*100.0f;
    if(drop>25){ score+=2; strcpy(riskReason,"Jump height -25%"); }
    else if(drop>15){ score+=1; strcpy(riskReason,"Jump height drop"); }
  }

  // 2. Impact load rising
  unsigned long elapsed = running ? (millis()-t0)/1000 : lastDur;
  if(elapsed>20 && peakImpFirst>0){
    float rise=(peakImpLast-peakImpFirst)/peakImpFirst*100.0f;
    if(rise>40){ score+=2; strcpy(riskReason,"Impact +40% rise"); }
    else if(rise>20){ score+=1; strcpy(riskReason,"Impact rising"); }
  }

  // 3. Cadence irregularity
  float irr=cadIrregularity();
  if(irr>120){ score+=2; strcpy(riskReason,"Stride irregular"); }
  else if(irr>60){ score+=1; }

  // 4. Session load vs history baseline
  if(histN>=2 && running){
    unsigned long avgDur=0; float avgImp=0;
    int n=min(histN,3);
    for(int i=0;i<n;i++){ avgDur+=hist[i].dur; avgImp+=hist[i].impacts; }
    avgDur/=n; avgImp/=n;
    unsigned long curDur=(millis()-t0)/1000;
    if(avgImp>0 && impacts>avgImp*1.4f && curDur<avgDur){ score+=1; strcpy(riskReason,"Load above baseline"); }
  }

  // 5. Jump strain (5 jumps reached)
  if(jumpStrain){ score+=3; snprintf(riskReason,sizeof(riskReason),"Strain: %d jumps",JUMP_STRAIN_AT); }

  if(score>=3) riskLevel=2;
  else if(score>=1) riskLevel=1;
  else riskLevel=0;

}

// ============================================================
//  Storage
// ============================================================
void saveHist(){ prefs.putBytes("h",hist,sizeof(hist)); prefs.putUChar("n",(uint8_t)histN); }
void loadAll(){
  soundOn  = prefs.getBool("snd",true);
  onlineOn = prefs.getBool("onl",true);
  histN    = prefs.getUChar("n",0);
  if(histN>MAX_SESS||prefs.getBytesLength("h")!=sizeof(hist)) histN=0;
  else prefs.getBytes("h",hist,sizeof(hist));
}
void saveSession(){
  if(lastDur<3) return;
  Session s; memset(&s,0,sizeof(s));
  s.dur=lastDur;
  s.steps   =min(steps,65535);
  s.jumps   =min(jumps,65535);
  s.impacts =min(impacts,65535);
  s.best    =(uint16_t)best;
  s.avgCad  =(uint16_t)min((unsigned long)65535, lastDur?(unsigned long)steps*60UL/lastDur:0UL);
  s.riskPeak=(uint8_t)riskLevel;
  int n=logN<40?logN:40; s.tn=n;
  for(int i=0;i<n;i++){
    if(logN<=40){ s.trace[i]=cadLog[i]; s.impTrace[i]=impLog[i]; }
    else{
      int a=i*logN/40, b=(i+1)*logN/40; if(b<=a)b=a+1;
      long sc=0,si=0; for(int j=a;j<b;j++){sc+=cadLog[j];si+=impLog[j];}
      s.trace[i]=sc/(b-a); s.impTrace[i]=si/(b-a);
    }
  }
  for(int i=(histN<MAX_SESS?histN:MAX_SESS-1);i>0;i--) hist[i]=hist[i-1];
  hist[0]=s; if(histN<MAX_SESS) histN++;
  saveHist();
}

// ============================================================
//  Session control
// ============================================================
void startSession(){
  t0=millis(); lastLog=t0;
  steps=jumps=impacts=stepN=0; best=0; ffStart=0;
  logN=0; impLogN=0; liveN=0; impLiveN=0;
  peakImpFirst=0; peakImpLast=0; firstTenCount=0;
  jumpFirst=0; jumpLast=0; jumpCount=0; siN=0;
  riskLevel=0; riskAlerted=false; cautionFlag=false;
  jumpStrain=false; alarmEnd=0;
  strcpy(riskReason,"Normal load");
  running=true;
  digitalWrite(LED,HIGH); beep(100);
}
void stopSession(){
  lastDur=(millis()-t0)/1000;
  running=false; alarmEnd=0; digitalWrite(BUZ,LOW);
  digitalWrite(LED,LOW);
  calcRisk(); saveSession(); beep(250);
}
void toggleSession(){ if(running) stopSession(); else startSession(); redraw=true; }

void logSample(float peakM){
  int c=min(cadence(),255);
  int imp=min((int)(peakM*2),255);
  if(logN<3600){ cadLog[logN]=c; impLog[logN]=imp; logN++; impLogN=logN; }
  if(liveN<60){ live[liveN]=c; impLive[liveN]=imp; liveN++; impLiveN=liveN; }
  else{ memmove(live,live+1,59); live[59]=c; memmove(impLive,impLive+1,59); impLive[59]=imp; }
}

// ============================================================
//  Networking (background task)
// ============================================================
void publishData(){
  char buf[256];
  unsigned long t=running?(millis()-t0)/1000:lastDur;
  snprintf(buf,sizeof(buf),
    "{\"id\":\"%s\",\"src\":\"wearable\",\"run\":%d,\"t\":%lu,"
    "\"steps\":%d,\"cad\":%d,\"jumps\":%d,\"best\":%.0f,\"imp\":%d,"
    "\"risk\":%d,\"riskReason\":\"%s\"}",
    ATHLETE_ID,running?1:0,t,steps,cadence(),jumps,best,impacts,
    riskLevel,riskReason);
  mqtt.publish(topic.c_str(),buf);
}
void netTask(void*){
  bool started=false;
  unsigned long lastWifi=0,lastMq=0,lastPub=0;
  for(;;){
    if(!onlineOn){
      if(started){ if(mqtt.connected())mqtt.disconnect(); WiFi.disconnect(true);WiFi.mode(WIFI_OFF);started=false; }
      netState=0; vTaskDelay(500/portTICK_PERIOD_MS); continue;
    }
    if(!started){WiFi.mode(WIFI_STA);WiFi.begin(WIFI_SSID,WIFI_PASS);started=true;lastWifi=millis();}
    if(WiFi.status()!=WL_CONNECTED){
      netState=1;
      if(millis()-lastWifi>20000){lastWifi=millis();WiFi.disconnect();WiFi.begin(WIFI_SSID,WIFI_PASS);}
      vTaskDelay(500/portTICK_PERIOD_MS); continue;
    }
    if(!mqtt.connected()){
      netState=2;
      if(millis()-lastMq>5000){
        lastMq=millis();
        String cid=String("aiq-")+ATHLETE_ID+"-"+String((uint32_t)ESP.getEfuseMac(),HEX);
        mqtt.connect(cid.c_str());
      }
    } else {
      netState=3; mqtt.loop();
      if(millis()-lastPub>=1000){lastPub=millis();publishData();}
    }
    vTaskDelay(50/portTICK_PERIOD_MS);
  }
}

// ============================================================
//  Drawing helpers
// ============================================================
void updateStatusIcons(){
  tft.fillRect(130,0,110,28,C_HEAD);
  if(running){ tft.fillCircle(142,14,5,ST77XX_RED);tft.setTextSize(1);tft.setTextColor(ST77XX_WHITE,C_HEAD);tft.setCursor(151,10);tft.print("REC"); }
  uint16_t nc=netState==3?C_GRN:(netState==0?C_DIM:C_AMB);
  tft.fillCircle(226,14,5,nc);
}
void drawHeader(const char* title){
  tft.fillRect(0,0,240,28,C_HEAD);
  tft.setTextSize(2);tft.setTextColor(ST77XX_WHITE,C_HEAD);
  tft.setCursor(8,6);tft.print(title);
  updateStatusIcons();
}
void drawHint(const char* s){
  tft.fillRect(0,296,240,24,C_BG);
  tft.setTextSize(1);tft.setTextColor(C_DIM,C_BG);
  tft.setCursor(8,302);tft.print(s);
}
void drawRow(int y,const char* t,bool sel){
  tft.fillRoundRect(8,y,224,34,5,sel?C_SEL:C_ROW);
  tft.setTextSize(2);tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(16,y+9);tft.print(t);
}
uint16_t riskColor(int r){ return r==2?C_RED:(r==1?C_AMB:C_GRN); }
const char* riskLabel(int r){ return r==2?"RED - DANGER":(r==1?"AMBER - CAUTION":"GREEN - NORMAL"); }

void blitGraph(int y,const uint8_t* d,int n,int minMax,const char* em,uint16_t lineCol){
  const int W=220,H=90;
  gcv.fillScreen(C_ROW); gcv.drawRect(0,0,W,H,C_DIM);
  for(int i=1;i<4;i++) gcv.drawFastHLine(1,i*H/4,W-2,C_GRID);
  int mx=minMax;
  for(int i=0;i<n;i++) if(d[i]>mx) mx=d[i];
  mx=((mx+19)/20)*20;
  gcv.setTextSize(1);gcv.setTextColor(C_DIM);
  gcv.setCursor(4,4);gcv.print(mx);
  if(n<2){gcv.setCursor(50,42);gcv.print(em);}
  else{
    int px=0,py=0;
    for(int i=0;i<n;i++){
      int x=2+i*(W-5)/(n-1);
      int yy=H-3-(int)d[i]*(H-6)/mx;
      if(i>0){gcv.drawLine(px,py,x,yy,lineCol);gcv.drawLine(px,py+1,x,yy+1,lineCol);}
      px=x;py=yy;
    }
  }
  tft.drawRGBBitmap(10,y,gcv.getBuffer(),W,H);
}

// ============================================================
//  Screens
// ============================================================
void drawMenu(){
  tft.fillScreen(C_BG); drawHeader("StrainTech");
  for(int i=0;i<MENU_N;i++) drawRow(40+i*46,MENU_ITEMS[i],i==menuSel);
  tft.setTextSize(1);tft.setTextColor(C_DIM,C_BG);
  tft.setCursor(8,196);
  char b[32]; snprintf(b,sizeof(b),"Saved: %d sessions",histN); tft.print(b);
  tft.setCursor(8,212);
  int ns=netState;
  tft.setTextColor(ns==3?C_GRN:(ns==0?C_DIM:C_AMB),C_BG);
  tft.print(ns==3?"Online (live)":(ns==0?"Offline mode":"Connecting..."));
  if(running){tft.setTextColor(ST77XX_RED,C_BG);tft.setCursor(8,228);tft.print("Session running");}
  drawHint("Tap:next  Hold:open");
}

void drawLive(bool full){
  if(full){tft.fillScreen(C_BG);drawHeader("StrainTech");}
  unsigned long s=running?(millis()-t0)/1000:lastDur;
  tft.setTextSize(2);
  tft.setTextColor(running?ST77XX_GREEN:ST77XX_YELLOW,C_BG);
  tft.setCursor(8,34);tft.print(running?"RECORDING   ":"READY       ");
  tft.setTextSize(4);tft.setTextColor(ST77XX_WHITE,C_BG);
  tft.setCursor(8,58);tft.printf("%lu:%02lu  ",s/60,s%60);
  tft.setTextSize(2);tft.setTextColor(ST77XX_WHITE,C_BG);
  tft.setCursor(8,106);tft.printf("Steps   %-6d",steps);
  tft.setCursor(8,130);tft.printf("Cadence %-6d",cadence());
  tft.setCursor(8,154);tft.printf("Jumps   %-6d",jumps);
  tft.setCursor(8,178);tft.printf("Best    %-4dcm",(int)best);
  tft.setCursor(8,202);tft.printf("Impacts %-6d",impacts);
  tft.fillRoundRect(8,228,224,30,5,riskColor(riskLevel));
  tft.setTextColor(ST77XX_WHITE,riskColor(riskLevel));
  tft.setCursor(16,235);tft.print(riskLabel(riskLevel));
  if(full) drawHint("Tap:graph  Hold:start/stop");
}

void drawGraphScr(bool full){
  if(full){tft.fillScreen(C_BG);drawHeader("StrainTech");}
  tft.setTextSize(1);tft.setTextColor(C_LINE,C_BG);tft.setCursor(8,32);tft.print("Cadence spm");
  blitGraph(44,live,liveN,120,running?"Collecting...":"Hold to start",C_LINE);
  tft.setTextColor(C_AMB,C_BG);tft.setCursor(8,142);tft.print("Impact load");
  blitGraph(154,impLive,impLiveN,200,running?"Collecting...":"Hold to start",C_AMB);
  if(full) drawHint("Tap:risk  Hold:start/stop");
}

void drawRiskScr(bool full){
  if(full){tft.fillScreen(C_BG);drawHeader("Risk screen");}
  uint16_t bc=riskColor(riskLevel);
  tft.fillRect(0,28,240,60,bc);
  tft.setTextSize(3);tft.setTextColor(ST77XX_WHITE,bc);
  tft.setCursor(12,38);tft.print(riskLevel==2?"DANGER ":(riskLevel==1?"CAUTION":"NORMAL "));
  tft.setTextSize(1);tft.setTextColor(ST77XX_WHITE,bc);tft.setCursor(12,70);
  tft.print(riskReason); tft.print("                ");

  tft.setTextSize(1);tft.setTextColor(C_DIM,C_BG);
  tft.setCursor(8,96); tft.print("Jump height drop:");
  tft.setTextColor(ST77XX_WHITE,C_BG);tft.setCursor(140,96);
  if(jumpFirst>0) tft.printf("%.0f->%.0fcm  ",jumpFirst,jumpLast);
  else tft.print("n/a        ");

  tft.setTextColor(C_DIM,C_BG);tft.setCursor(8,114);tft.print("Impact trend:");
  tft.setTextColor(ST77XX_WHITE,C_BG);tft.setCursor(140,114);
  if(peakImpFirst>0){float r=(peakImpLast-peakImpFirst)/peakImpFirst*100;tft.printf("%+.0f%%    ",r);}
  else tft.print("n/a    ");

  tft.setTextColor(C_DIM,C_BG);tft.setCursor(8,132);tft.print("Stride irregular:");
  tft.setTextColor(ST77XX_WHITE,C_BG);tft.setCursor(140,132);tft.printf("%.0fms   ",cadIrregularity());

  tft.setTextColor(C_DIM,C_BG);tft.setCursor(8,150);tft.print("Session time:");
  tft.setTextColor(ST77XX_WHITE,C_BG);tft.setCursor(140,150);
  unsigned long s=running?(millis()-t0)/1000:lastDur;
  tft.printf("%lu:%02lu   ",s/60,s%60);

  tft.setTextColor(C_DIM,C_BG);tft.setCursor(8,168);tft.print("Cadence now:");
  tft.setTextColor(ST77XX_WHITE,C_BG);tft.setCursor(140,168);tft.printf("%d spm   ",cadence());

  blitGraph(188,live,liveN,160,running?"No data yet":"Hold to start",C_LINE);
  if(full) drawHint("Tap:menu  Hold:start/stop");
}

void drawHistScr(){
  tft.fillScreen(C_BG);drawHeader("History");
  if(histN==0){
    tft.setTextColor(C_DIM,C_BG);tft.setTextSize(2);tft.setCursor(8,60);tft.print("No saved sessions");
    drawRow(100,"< Back",true);
  } else {
    for(int r=0;r<5;r++){
      int idx=histTop+r;
      if(idx>histN) break;
      char b[32];
      if(idx<histN){
        unsigned long d=hist[idx].dur;
        snprintf(b,sizeof(b),"%d %lu:%02lu %dst [%s]",idx+1,d/60,d%60,
          hist[idx].steps,
          hist[idx].riskPeak==2?"RED":(hist[idx].riskPeak==1?"AMB":"OK"));
      } else snprintf(b,sizeof(b),"< Back");
      drawRow(42+r*46,b,idx==histSel);
    }
  }
  drawHint("Tap:next  Hold:open");
}

void drawDetailScr(){
  tft.fillScreen(C_BG);drawHeader("Session detail");
  Session &s=hist[detailIdx];
  uint16_t bc=riskColor(s.riskPeak);
  tft.fillRoundRect(8,32,224,22,4,bc);
  tft.setTextSize(1);tft.setTextColor(ST77XX_WHITE,bc);
  tft.setCursor(16,38);tft.print(riskLabel(s.riskPeak));
  tft.setTextSize(1);tft.setTextColor(ST77XX_WHITE,C_BG);
  tft.setCursor(8, 62);tft.printf("Time    %lu:%02lu",(unsigned long)s.dur/60,(unsigned long)s.dur%60);
  tft.setCursor(8, 76);tft.printf("Steps   %u  Cad %u",s.steps,s.avgCad);
  tft.setCursor(8, 90);tft.printf("Jumps   %u  Best %ucm",s.jumps,s.best);
  tft.setCursor(8,104);tft.printf("Impacts %u",s.impacts);
  tft.setTextColor(C_LINE,C_BG);tft.setCursor(8,120);tft.print("Cadence trace:");
  blitGraph(132,s.trace,s.tn,160,"Too short",C_LINE);
  tft.setTextColor(C_AMB,C_BG);tft.setCursor(8,228);tft.print("Impact trace:");
  blitGraph(240,s.impTrace,s.tn,200,"Too short",C_AMB);
  drawHint("Tap/Hold: back");
}

void drawSettingsScr(){
  tft.fillScreen(C_BG);drawHeader("Settings");
  char b[28];
  snprintf(b,sizeof(b),"Sound: %s",soundOn?"ON":"OFF");   drawRow(40,b,setSel==0);
  snprintf(b,sizeof(b),"Online: %s",onlineOn?"ON":"OFF"); drawRow(84,b,setSel==1);
  drawRow(128,clearArmed?"Hold to confirm":"Clear history",setSel==2);
  drawRow(172,"< Back",setSel==3);
  tft.setTextSize(1);tft.setTextColor(C_DIM,C_BG);
  tft.setCursor(8,214);tft.print("Online OFF = fully standalone");
  drawHint("Tap:next  Hold:set");
}

void drawCurrent(bool full){
  switch(scr){
    case S_MENU:   drawMenu();          break;
    case S_LIVE:   drawLive(full);      break;
    case S_GRAPH:  drawGraphScr(full);  break;
    case S_RISK:   drawRiskScr(full);   break;
    case S_HIST:   drawHistScr();       break;
    case S_DETAIL: drawDetailScr();     break;
    case S_SET:    drawSettingsScr();   break;
  }
}

// ============================================================
//  Button actions
// ============================================================
void handleButton(int ev){
  redraw=true;
  switch(scr){
    case S_MENU:
      if(ev==1) menuSel=(menuSel+1)%MENU_N;
      else if(ev==2){
        if(menuSel==0) scr=S_LIVE;
        else if(menuSel==1){scr=S_HIST;histSel=0;histTop=0;}
        else {scr=S_SET;setSel=0;clearArmed=false;}
      }
      break;
    case S_LIVE:
      if(ev==1) scr=S_GRAPH;
      else if(ev==2) toggleSession();
      break;
    case S_GRAPH:
      if(ev==1) scr=S_RISK;
      else if(ev==2) toggleSession();
      break;
    case S_RISK:
      if(ev==1) scr=S_MENU;
      else if(ev==2) toggleSession();
      break;
    case S_HIST:
      if(ev==1){
        histSel=(histSel+1)%(histN+1);
        if(histSel<histTop) histTop=histSel;
        if(histSel>=histTop+5) histTop=histSel-4;
      } else if(ev==2){
        if(histSel>=histN) scr=S_MENU;
        else {detailIdx=histSel;scr=S_DETAIL;}
      }
      break;
    case S_DETAIL:
      scr=S_HIST; break;
    case S_SET:
      if(ev==1){setSel=(setSel+1)%4;clearArmed=false;}
      else if(ev==2){
        if(setSel==0){soundOn=!soundOn;prefs.putBool("snd",soundOn);}
        else if(setSel==1){onlineOn=!onlineOn;prefs.putBool("onl",onlineOn);}
        else if(setSel==2){
          if(clearArmed){histN=0;memset(hist,0,sizeof(hist));saveHist();clearArmed=false;beep(150);}
          else {clearArmed=true;armTime=millis();}
        } else scr=S_MENU;
      }
      break;
  }
  beep(ev==2?30:10);
}

// ============================================================
//  Setup / loop
// ============================================================
void setup(){
  Serial.begin(115200);
  pinMode(BTN,INPUT_PULLUP); pinMode(BUZ,OUTPUT); pinMode(LED,OUTPUT);
  tft.init(240,320); tft.setRotation(0); tft.setTextWrap(false); tft.fillScreen(C_BG);
  tft.setTextColor(ST77XX_WHITE); tft.setTextSize(3); tft.setCursor(20,120); tft.print("StrainTech");
  tft.setTextSize(1); tft.setTextColor(C_DIM,C_BG); tft.setCursor(20,160); tft.print("Muscle strain early-warning");
  Wire.begin(21,22);
  if(!mpuInit()){
    tft.fillScreen(C_BG);tft.setTextColor(ST77XX_RED);tft.setTextSize(2);
    tft.setCursor(8,8);tft.print("MPU6050 not found");
    while(true) delay(1000);
  }
  prefs.begin("aiq",false); loadAll();
  topic=String("athleteiq/")+ATHLETE_ID+"/live";
  mqtt.setServer(MQTT_HOST,1883);
  xTaskCreatePinnedToCore(netTask,"net",8192,NULL,1,NULL,0);
  beep(80); delay(800); redraw=true;
}

void loop(){
  int ev=pollButton();
  if(ev) handleButton(ev);

  // real sensor
  float m; float peakM=0;
  if(!readAccelMag(m)) m=lp;
  unsigned long now=millis();
  lp=lp*0.8+m*0.2;

  if(running){
    if(m>peakM) peakM=m;

    // strain alarm: rapid beeping, non-blocking
    if(alarmEnd){
      if(soundOn && (long)(alarmEnd-now)>0) digitalWrite(BUZ,(now/70)%2?HIGH:LOW);
      else { alarmEnd=0; digitalWrite(BUZ,LOW); }
    }

    // 5-second caution buzz (once per session)
    if(CAUTION_SEC>0 && !cautionFlag && now-t0>=(unsigned long)CAUTION_SEC*1000UL){
      cautionFlag=true;
      beepPattern(2,150,100);
      calcRisk();
    }

    // impact (no beep on landings)
    if(m>IMPACT&&now-lastImp>500){
      impacts++; lastImp=now;
      if(firstTenCount<10){peakImpFirst=max(peakImpFirst,m);firstTenCount++;}
      peakImpLast=max(peakImpLast-(peakImpLast*0.05f),m);
    }

    // jumps
    if(m<FREEFALL){if(!ffStart)ffStart=now;}
    else if(ffStart){
      float t=(now-ffStart)/1000.0;
      if(t>0.15&&t<1.0){
        jumps++;
        float h=9.81f*t*t/8.0f*100.0f;
        best=max(best,h);
        if(jumpCount<4) jumpFirst=max(jumpFirst,h);
        jumpLast=h; jumpCount++;
        if(jumps==JUMP_STRAIN_AT && !jumpStrain){
          jumpStrain=true;
          riskAlerted=true;            // skip the blocking red beeps, the alarm handles it
          alarmEnd=now+ALARM_MS;
          calcRisk();
        }
      }
      ffStart=0;
    }

    // steps
    if(m>STEP_MIN&&m>lp+STEP_OVER_AVG&&now-lastStep>280){
      if(siN>0){stepIntervals[siN%20]=(uint32_t)(now-lastStep);siN++;}
      steps++;lastStep=now;stepTimes[stepN%8]=now;stepN++;
      if(siN==0) siN=1;
    }
    if(now-lastLog>=1000){lastLog+=1000;logSample(peakM);calcRisk();}
  }

  // screen refresh
  static int lastKey=-1;
  static unsigned long lastDraw=0;
  int key=(running?8:0)+netState+riskLevel*16;
  if(clearArmed&&now-armTime>3000){clearArmed=false;if(scr==S_SET)redraw=true;}
  if(redraw){drawCurrent(true);redraw=false;lastDraw=now;lastKey=key;}
  else if(key!=lastKey){lastKey=key;drawCurrent(true);lastDraw=now;}
  else if((scr==S_LIVE||scr==S_RISK)&&now-lastDraw>500){drawCurrent(false);lastDraw=now;}
  else if(scr==S_GRAPH&&now-lastDraw>1000){drawCurrent(false);lastDraw=now;}

  delay(10);
}