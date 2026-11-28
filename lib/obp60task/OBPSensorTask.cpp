#if defined BOARD_OBP60S3 || defined BOARD_OBP40S3
#include <Adafruit_Sensor.h>            // Adafruit Lib for sensors
#include <Adafruit_BME280.h>            // Adafruit Lib for BME280
#include <Adafruit_BMP280.h>            // Adafruit Lib for BMP280
#include <Adafruit_BMP085.h>            // Adafruit Lib for BMP085 and BMP180
#include <HTU21D.h>                     // Lib for SHT21/HTU21
#include "AS5600.h"                     // Lib for magnetic rotation sensor AS5600
#include <INA226.h>                     // Lib for power management IC INA226
#include <Ticker.h>                     // Timer Lib for timer
#include <RTClib.h>                     // DS1388 RTC
#include <OneWire.h>                    // 1Wire Lib
#include <DallasTemperature.h>          // Lib for DS18B20
#include "OBPSensorTask.h"              // Lib for sensor reading
#include "OBP60Hardware.h"              // Hardware definitions
#include "N2kMessages.h"                // Lib for NMEA2000
#include "NMEA0183.h"                   // Lib for NMEA0183
#include "ObpNmea0183.h"                // Check NMEA0183 sentence for uncorrect content
#include "OBP60Extensions.h"            // Lib for hardware extensions
#include "movingAvg.h"                  // Lib for moving average building
#include "time.h"                       // For getting NTP time
#include <ESP32Time.h>                  // Internal ESP32 RTC clock

// Timer for hardware functions
Ticker Timer1(blinkingFlashLED, 500);   // Start Timer1 for flash LED all 500ms

// INA226 power sensor channel (battery, solar, generator)
struct PowerSensor {
    INA226 ina;
    uint8_t number;             // Module number for logging (1...3)
    bool ready = false;         // Initialized and ready to use
    float maxCurrent = 10.0;    // Max. current of shunt [A] at SHUNT_VOLTAGE
    float corrFactor = 1.0;     // Correction factor for fix calibration /* obsolete because of INA library issue */
    float shuntResistor = SHUNT_VOLTAGE / 10.0; // Shunt resistor [Ohm], set in init()

    PowerSensor(uint8_t addr, uint8_t num) : ina(addr), number(num) {}

    // Sensor initialization & calibration
    bool init(const String &shunt, GwLog *logger) {
        if (!ina.begin()) {
            LOG_DEBUG(GwLog::ERROR, "Modul %d INA226 not found, check wiring", number);
            return false;
        }
        LOG_DEBUG(GwLog::LOG, "Modul %d INA226 found", number);
        maxCurrent = shunt.toFloat();
        if (maxCurrent <= 0) {
            maxCurrent = 10;
        }
        shuntResistor = SHUNT_VOLTAGE / maxCurrent;   // Shunt resistor for max. shunt voltage 75mV
        LOG_DEBUG(GwLog::LOG, "Calibration Modul %d INA226, Imax:%3.0fA Rs:%7.5fOhm Us:%5.3f", number, maxCurrent, shuntResistor, SHUNT_VOLTAGE);
        // ina.setMaxCurrentShunt(maxCurrent, shuntResistor);
        ina.setMaxCurrentShunt(10, 0.01);   // Calibration with fix values (because the original values outer range) /* obsolete */
        corrFactor = (maxCurrent / 10) * (0.001 / shuntResistor) / (maxCurrent / 100); // Correction factor for fix calibration /* obsolete */
        ready = true;
        return true;
    }

    // Read bus voltage [V] limited to 0...30V and current [A] with zero jitter suppression
    void read(double &voltage, double &current) {
        voltage = ina.getBusVoltage();
        if (voltage < 0) {
            voltage = 0;       // Limiter for voltage average building
        }
        if (voltage > 30) {
            voltage = 30;
        }
        // current = ina.getCurrent() * corrFactor; // Can only read 40-50% of shunt range due to INA driver limitations
        current = ina.getShuntVoltage() / shuntResistor;  // I=U/R; uses full range shunt range; no need for corrFactor
        if (fabs(current) <= 0.015 * maxCurrent / 100) {
            current = 0;                    // Eliminates bit jitter by zero current values
        }
    }
};

// Environment sensor type found at init
enum class EnvSensor : uint8_t { None, BME280_RDY, BMP280_RDY, BMP180_RDY, SHT21_RDY };

// Function of rotation sensor AS5600
enum class RotFunction : uint8_t { None, Rudder, Wind, Trim };

static RotFunction parseRotFunction(const String &s) {
    if (s == "Rudder") return RotFunction::Rudder;
    if (s == "Wind") return RotFunction::Wind;
    if (s == "Mast" || s == "Keel" || s == "Trim" || s == "Boom") return RotFunction::Trim;
    return RotFunction::None;
}

// Initialization for all sensors (RS232, I2C, 1Wire, IOs)
//####################################################################################

void sensorTask(void *param){
    SharedData *shared = (SharedData *)param;
    GwApi *api = shared->api;
    GwLog *logger = api->getLogger();
    LOG_DEBUG(GwLog::LOG, "Sensor task started");
    SensorData sensors;
    ObpNmea0183 NMEA0183;

    Adafruit_BME280 bme280;         // Evironment sensor BME280
    Adafruit_BMP280 bmp280;         // Evironment sensor BMP280
    Adafruit_BMP085 bmp085;         // Evironment sensor BMP085 and BMP180
    HTU21D sht21(HTU21D_RES_RH12_TEMP14); // Environment sensor SHT21 and HTU21
    AMS_5600 as5600;                // Rotation sensor AS5600
    PowerSensor powBattery(INA226_I2C_ADDR1, 1);   // Power management sensor INA226 Battery
    PowerSensor powSolar(INA226_I2C_ADDR2, 2);     // Power management sensor INA226 Solar
    PowerSensor powGenerator(INA226_I2C_ADDR3, 3); // Power management sensor INA226 Generator
    RTC_DS1388 ds1388;              // RTC DS1388
    OneWire oneWire(OBP_1WIRE);     // 1Wire bus
    DallasTemperature ds18b20(&oneWire);// Sensors for DS18B20
    DeviceAddress tempDevAddr[8];        // DS18B20 device addresses

    // Init sensor stuff
    bool oneWire_ready = false;     // 1Wire initialized and ready to use
    bool iRTC_ready = false;        // Software RTC initialized and ready to use
    bool RTC_ready = false;         // DS1388 initialized and ready to use
    bool GPS_ready = false;         // GPS initialized and ready to use
    bool N2K_GPS_ready = false;     // GPS time on N2K bus
    EnvSensor envSensor = EnvSensor::None; // Environment sensor initialized and ready to use
    bool AS5600_ready = false;      // AS5600 initialized and ready to use

    // Create integer arrays for average building
    const int avgsize = 300;
    movingAvg<int16_t> batV(avgsize);   // Battery voltage (V*100): internal ADC or INA226 #1
    movingAvg<int16_t> batC(avgsize);   // Battery current (C*10): INA226 #1 only

    // Start timer
    Timer1.start(); // Start Timer1 for blinking LED

    // Direction settings for NMEA0183
    String nmea0183Mode = api->getConfig()->getConfigItem(api->getConfig()->serialDirection, true)->asString();
    LOG_DEBUG(GwLog::LOG, "NMEA0183 Mode is: %s", nmea0183Mode.c_str());
    pinMode(OBP_DIRECTION_PIN, OUTPUT);
    if (nmea0183Mode == "receive" || nmea0183Mode == "off")
    {
        digitalWrite(OBP_DIRECTION_PIN, false);
    }
    if (nmea0183Mode == "send")
    {
        digitalWrite(OBP_DIRECTION_PIN, true);
    }

    // Internal voltage sensor initialization
    String powsensor1 = api->getConfig()->getConfigItem(api->getConfig()->usePowSensor1, true)->asString();
    double voffset = (api->getConfig()->getConfigItem(api->getConfig()->vOffset,true)->asString()).toFloat();
    double vslope = (api->getConfig()->getConfigItem(api->getConfig()->vSlope,true)->asString()).toFloat();
    const bool intPowSensorOn = (powsensor1 == "off");   // Internal ADC voltage measurement
    if(intPowSensorOn){
        #ifdef VOLTAGE_SENSOR
        float rawVoltage = (float(analogRead(OBP_ANALOG0)) * 3.3 / 4096 + 0.53) * 2;   // Vin = 1/2 for OBP40
        #else
        float rawVoltage = (float(analogRead(OBP_ANALOG0)) * 3.3 / 4096 + 0.17) * 20;   // Vin = 1/20 for OBP60    
        #endif
        sensors.batteryVoltage = rawVoltage * vslope + voffset; // Calibration
        #ifdef LIPO_ACCU_1200
        sensors.BatteryChargeStatus = 0;    // Set to discharging
        sensors.batteryLevelLiPo = 0;       // Level 0...100%
        #endif
        sensors.batteryCurrent = 0;
        sensors.batteryPower = 0;
        // Fill average array with start values; no current measurement with internal ADC
        batV.begin();
        for (int i=1; i<=avgsize+1; ++i) {
            batV.reading(int16_t(sensors.batteryVoltage * 100));
        }
    }

    // Settings for 1Wire bus
    String oneWireOn=api->getConfig()->getConfigItem(api->getConfig()->useTempSensor,true)->asString();
    int numberOfDevices = 0;
    if(oneWireOn == "DS18B20"){
        ds18b20.begin();
        numberOfDevices = ds18b20.getDeviceCount();
        // Limit for 8 sensors
        if(numberOfDevices > 8){
            numberOfDevices = 8;
        }
        if (numberOfDevices < 1) {
            oneWire_ready = false;
            LOG_DEBUG(GwLog::ERROR,"Modul DS18B20 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"1Wire modul found at:");
            for(int i=0;i<numberOfDevices; i++){
                // Search the wire for address once and cache it
                if(ds18b20.getAddress(tempDevAddr[i], i)){
                    const uint8_t *a = tempDevAddr[i];
                    LOG_DEBUG(GwLog::LOG,"DS18B20-%01d: %02X%02X%02X%02X%02X%02X%02X%02X",
                        i, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
                } else {
                    memset(tempDevAddr[i], 0, sizeof(DeviceAddress)); // Invalid address -> getTempC() fails CRC check
                    LOG_DEBUG(GwLog::LOG,"DS18B20-%01d: Sensor with errors, check wiring!", i);
                }
            }
            ds18b20.setWaitForConversion(false); // non-blocking conversion
            ds18b20.requestTemperatures();       // no busy-waiting up to 750ms; result is read next cycle
            oneWire_ready = true;
        }
    }

    // Settings for RTC
    String rtcOn=api->getConfig()->getConfigItem(api->getConfig()->useRTC,true)->asString();
    if(rtcOn == "DS1388"){
        if (!ds1388.begin()) {
            RTC_ready = false;
            LOG_DEBUG(GwLog::ERROR,"Modul DS1388 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul DS1388 found");
            uint year = ds1388.now().year();
            if(year < 2023){
                // ds1388.adjust(DateTime(__DATE__, __TIME__));  // Set date and time from PC file time
            }
            RTC_ready = true;
            sensors.rtcValid = true;
        }
    }

    // Settings for GPS sensors
    String gpsOn=api->getConfig()->getConfigItem(api->getConfig()->useGPS,true)->asString();

    uint hdopAccuracy = uint(api->getConfig()->getConfigItem(api->getConfig()->hdopAccuracy,true)->asInt());
    if(gpsOn == "NEO-6M" || gpsOn == "NEO-M8N" || gpsOn == "ATGM336H"){
        Serial2.begin(9600, SERIAL_8N1, OBP_GPS_RX, OBP_GPS_TX, false); // not inverted (false)
        if (!Serial2) {
            LOG_DEBUG(GwLog::ERROR,"GPS modul %s not found, check wiring", gpsOn.c_str());
            GPS_ready = false;
            }
        else{
            LOG_DEBUG(GwLog::LOG,"GPS modul %s found", gpsOn.c_str());
            NMEA0183.SetMessageStream(&Serial2);
            NMEA0183.Open();
            GPS_ready = true;
        }
    }

    // Settings for environment sensors on I2C bus
    String envSensors=api->getConfig()->getConfigItem(api->getConfig()->useEnvSensor,true)->asString();

    if(envSensors == "BME280"){
        if (!bme280.begin(BME280_I2C_ADDR)) {
            LOG_DEBUG(GwLog::ERROR,"Modul BME280 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul BME280 found");
            sensors.airTemperature = bme280.readTemperature();
            sensors.airPressure = bme280.readPressure();
            sensors.airHumidity = bme280.readHumidity();
            envSensor = EnvSensor::BME280_RDY;
        }
    }
    else if(envSensors == "BMP280"){
        if (!bmp280.begin(BMP280_I2C_ADDR)) {
            LOG_DEBUG(GwLog::ERROR,"Modul BMP280 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul BMP280 found");
            sensors.airTemperature = bmp280.readTemperature();
            sensors.airPressure = bmp280.readPressure();
            envSensor = EnvSensor::BMP280_RDY;
        }
    }
    else if(envSensors == "BMP085" || envSensors == "BMP180"){
        if (!bmp085.begin()) {
            LOG_DEBUG(GwLog::ERROR,"Modul BMP085/BMP180 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul BMP085/BMP180 found");
            sensors.airTemperature = bmp085.readTemperature();
            sensors.airPressure = bmp085.readPressure();
            envSensor = EnvSensor::BMP180_RDY;
        }
    }
    else if(envSensors == "HTU21" || envSensors == "SHT21"){
        if (!sht21.begin()) {
            LOG_DEBUG(GwLog::ERROR,"Modul HTU21/SHT21 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul HTU21/SHT21 found");
            sensors.airHumidity = sht21.readCompensatedHumidity();
            sensors.airTemperature = sht21.readTemperature();
            envSensor = EnvSensor::SHT21_RDY;
        }
    }

    // Settings for rotation sensors AS5600 on I2C bus
    String rotSensor = api->getConfig()->getConfigItem(api->getConfig()->useRotSensor, true)->asString();
    const RotFunction rotFunction = parseRotFunction(api->getConfig()->getConfigItem(api->getConfig()->rotFunction, true)->asString());

    if(rotSensor == "AS5600"){
        Wire.beginTransmission(AS5600_I2C_ADDR);
        if (Wire.endTransmission() != 0) {
            LOG_DEBUG(GwLog::ERROR,"Modul AS5600 not found, check wiring");
        }
        else{
            LOG_DEBUG(GwLog::LOG,"Modul AS5600 found");
            sensors.rotationAngle = DegToRad(as5600.getRawAngle() * 0.087);   // 0...4095 segments = 0.087 degree
            //sensors.magnitude = as5600.getMagnitude();              // Magnetic magnitude in [mT]
            AS5600_ready = true;
        }
    }

    // Settings for power amangement sensors INA226 #1 for Battery on I2C bus
    String shunt1 = api->getConfig()->getConfigItem(api->getConfig()->shunt1, true)->asString();
    // Settings for power amangement sensors INA226 #1 for Solar on I2C bus
    String powsensor2 = api->getConfig()->getConfigItem(api->getConfig()->usePowSensor2, true)->asString();
    String shunt2 = api->getConfig()->getConfigItem(api->getConfig()->shunt2, true)->asString();
    // Settings for power amangement sensors INA226 #1 for Generator on I2C bus
    String powsensor3 = api->getConfig()->getConfigItem(api->getConfig()->usePowSensor3, true)->asString();
    String shunt3 = api->getConfig()->getConfigItem(api->getConfig()->shunt3, true)->asString();

    // Power sensors enabled in config (INA219 is selectable, but not implemented: values stay 0)
    const bool powSensor1On = (powsensor1 == "INA219" || powsensor1 == "INA226");
    const bool powSensor2On = (powsensor2 == "INA219" || powsensor2 == "INA226");
    const bool powSensor3On = (powsensor3 == "INA219" || powsensor3 == "INA226");

    // Battery sensor initialization
    if(powsensor1 == "INA226" && powBattery.init(shunt1, logger)){
        powBattery.read(sensors.batteryVoltage, sensors.batteryCurrent);
        sensors.batteryPower = sensors.batteryVoltage * sensors.batteryCurrent;
        // Fill average arrays with start values
        batV.begin();
        batC.begin();
        for (int i=1; i<=avgsize+1; ++i) {
            batV.reading(int16_t(sensors.batteryVoltage * 100));
            batC.reading(int16_t(sensors.batteryCurrent * 10));
        }
    }

    // Solar sensor initialization
    if(powsensor2 == "INA226" && powSolar.init(shunt2, logger)){
        powSolar.read(sensors.solarVoltage, sensors.solarCurrent);
        sensors.solarPower = sensors.solarVoltage * sensors.solarCurrent;
    }

    // Generator sensor initialization
    if(powsensor3 == "INA226" && powGenerator.init(shunt3, logger)){
        powGenerator.read(sensors.generatorVoltage, sensors.generatorCurrent);
        sensors.generatorPower = sensors.generatorVoltage * sensors.generatorCurrent;
    }

    int rotoffset = api->getConfig()->getConfigItem(api->getConfig()->rotOffset,true)->asInt();

    unsigned long loopCounter = 0;       // Loop counter for 1Wire data transmission
    const unsigned long t0 = pdTICKS_TO_MS(xTaskGetTickCount());
    unsigned long starttime0 = t0;       // GPS update all 100ms
    unsigned long starttime5 = t0;       // Voltage update all 1s
    unsigned long starttime6 = t0;       // Environment sensor update all 2s
    unsigned long starttime7 = t0;       // Rotation sensor update all 500ms
    unsigned long starttime8 = t0;       // Battery power sensor update all 1s
    unsigned long starttime9 = t0;       // Solar power sensor update all 1s
    unsigned long starttime10 = t0;      // Generator power sensor update all 1s
    unsigned long starttime11 = t0;      // Copy GPS data to RTC all 1min
    unsigned long starttime12 = t0;      // Get RTC data all 500ms
    unsigned long starttime13 = t0;      // Get 1Wire sensor data all 2s

    tN2kMsg N2kMsg;
    shared->setSensorData(sensors); //set initially read values

    GwApi::BoatValue *gpsdays=new GwApi::BoatValue(GwBoatData::_GPSD);
    GwApi::BoatValue *gpsseconds=new GwApi::BoatValue(GwBoatData::_GPST);
    GwApi::BoatValue *hdop=new GwApi::BoatValue(GwBoatData::_HDOP);
    GwApi::BoatValue *valueList[]={gpsdays, gpsseconds, hdop};

    // Internal iRTC with NTP init
    ESP32Time rtc(0);
    if (api->getConfig()->getString(api->getConfig()->timeSource) == "iRTC") {
        GwApi::Status status;
        api->getStatus(status);
        if (status.wifiClientConnected) {
            const char *ntpServer = api->getConfig()->getCString(api->getConfig()->timeServer);
            LOG_DEBUG(GwLog::LOG,"Fetching date and time from NTP server '%s'.", ntpServer);
            configTime(0, 0, ntpServer); // get time in UTC
            struct tm timeinfo;
            if (getLocalTime(&timeinfo)) {
                LOG_DEBUG(GwLog::LOG,"NTP time: %04d-%02d-%02d %02d:%02d:%02d UTC", timeinfo.tm_year+1900, timeinfo.tm_mon+1, timeinfo.tm_mday, timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
                rtc.setTimeStruct(timeinfo);
                iRTC_ready = true;
                sensors.rtcValid = true;
            } else {
                LOG_DEBUG(GwLog::LOG,"NTP time fetch failed!");
            }
        } else {
            LOG_DEBUG(GwLog::LOG,"Wifi client not connected, NTP not available.");
        }
    }

    // Sensor task loop runs with 100ms
    //####################################################################################

    TickType_t lastWake = xTaskGetTickCount();
    while (true){
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(100)); // Precise loop period 100ms, independent of processing time
        Timer1.update();            // Update for Timer1
        const unsigned long now = pdTICKS_TO_MS(lastWake);
        if (now - starttime0 >= 100)
        {
            starttime0 = now;
            // Send NMEA0183 GPS data on several bus systems (N2K an 0183) all 100ms
            if (GPS_ready == true && hdop->value <= hdopAccuracy)
            {
                SNMEA0183Msg NMEA0183Msg;
                while (NMEA0183.GetMessageCor(NMEA0183Msg))
                {
                    api->sendNMEA0183Message(NMEA0183Msg);
                }
            }
            
        }

        /*
        Time set logic for RTC and N2K
        ###############################

        iRTC = Software RTC updatetd with NTP via internet
        RTC = RTC chip on PCB
        GPS = GPS Receiver on PCB
        N2K = GPS time on N2K od 183 bus
        0 = device not ready
        1 = device ready
        X = independend
        () = source for set time N2K
        -> = set RTC via iRTC
        <- = set RTC via GPS

        iRTC  RTC  GPS N2K
          0    0    0  (1)
          0    0   (1)  X 
          0   (1)   0   X 
          0    1 <-(1)  X 
         (1)   0    0   X 
          1    0   (1)  X 
          1 ->(1)   0   X 
          1    1 <-(1)  X 

        */

        // If RTC DS1388 ready, then copy iRTC and GPS data to RTC all 1 min
        if (now - starttime11 >= 1*60*1000)
        {
            starttime11 = now;
            // Set RTC chip via iRTC (NTP)
            if(iRTC_ready == true && RTC_ready == true && GPS_ready == false){
                GwApi::Status status;
                api->getStatus(status);
                // Check WiFi connection
                if (status.wifiClientConnected) {
                    sensors.rtcTime = rtc.getTimeStruct();  // Get time from software RTC (iRTC)      
                    DateTime now = DateTime(
                        sensors.rtcTime.tm_year + 1900,
                        sensors.rtcTime.tm_mon + 1,
                        sensors.rtcTime.tm_mday,
                        sensors.rtcTime.tm_hour,
                        sensors.rtcTime.tm_min,
                        sensors.rtcTime.tm_sec
                    );   
                    ds1388.adjust(now);
                }    
            }
            // Set RTC chip via internal GPS
            if(RTC_ready == true && GPS_ready == true){
                api->getBoatDataValues(3,valueList);
                if(gpsdays->valid && gpsseconds->valid && hdop->valid){
                    long ts = tNMEA0183Msg::daysToTime_t(gpsdays->value - (30*365+7))+floor(gpsseconds->value); // Adjusted to reference year 2000 (-30 years and 7 days for switch years)
                    // sample input: date = "Dec 26 2009", time = "12:34:56"
                    // ds1388.adjust(DateTime("Dec 26 2009", "12:34:56"));
                    DateTime adjusttime(ts);
                    LOG_DEBUG(GwLog::LOG,"Adjust RTC time via internal GPS: %04d/%02d/%02d %02d:%02d:%02d",adjusttime.year(), adjusttime.month(), adjusttime.day(), adjusttime.hour(), adjusttime.minute(), adjusttime.second());
                    // Adjust RTC time as unix time value
                    ds1388.adjust(adjusttime);
                }
            }    
        }

        // Set RTC chip via N2K or 183 in case the internal GPS is off (only one time)
        if(N2K_GPS_ready == false && RTC_ready == true && GPS_ready == false){
            api->getBoatDataValues(3,valueList);
            if(gpsdays->valid && gpsseconds->valid && hdop->valid){
                long ts = tNMEA0183Msg::daysToTime_t(gpsdays->value - (30*365+7))+floor(gpsseconds->value); // Adjusted to reference year 2000 (-30 years and 7 days for switch years)
                // sample input: date = "Dec 26 2009", time = "12:34:56"
                // ds1388.adjust(DateTime("Dec 26 2009", "12:34:56"));
                DateTime adjusttime(ts);
                LOG_DEBUG(GwLog::LOG,"Adjust RTC time via N2K/183: %04d/%02d/%02d %02d:%02d:%02d",adjusttime.year(), adjusttime.month(), adjusttime.day(), adjusttime.hour(), adjusttime.minute(), adjusttime.second());
                // Adjust RTC time as unix time value
                ds1388.adjust(adjusttime);
                // N2K GPS time ready
                N2K_GPS_ready = true;
            }    
        }

        // Send RTC date and time to N2K all 500ms
        if (now - starttime12 >= 500)
        {
            starttime12 = now;
            // Send date and time from RTC chip if GPS not ready
            if (RTC_ready) {        // only true if configured as DS1388 and found
                DateTime dt = ds1388.now();
                sensors.rtcTime.tm_year  = dt.year() - 1900; // Save values in SensorData
                sensors.rtcTime.tm_mon = dt.month() - 1;
                sensors.rtcTime.tm_mday = dt.day();
                sensors.rtcTime.tm_hour = dt.hour();
                sensors.rtcTime.tm_min = dt.minute();
                sensors.rtcTime.tm_sec = dt.second();
                sensors.rtcTime.tm_isdst = 0; // Not considering daylight saving time

                // If GPS not ready or installed then send RTC time on bus
                // TODO If there are other time sources on the bus there should
                //      be a logic not to send or to send with lower frequency
                //      or something totally different
                if ((GPS_ready == false) || (GPS_ready == true && hdop->valid == false)) {
                    // TODO implement daysAt1970 and sysTime as methods of DateTime
                    const short daysOfYear[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
                    uint16_t switchYear = ((dt.year()-1)-1968)/4 - ((dt.year()-1)-1900)/100 + ((dt.year()-1)-1600)/400;
                    long daysAt1970 = (dt.year()-1970)*365 + switchYear + daysOfYear[dt.month()-1] + dt.day()-1;
                    // If switch year then add one day
                    if ((dt.month() > 2) && (dt.year() % 4 == 0  && (dt.year() % 100 != 0 || dt.year() % 400 == 0))) {
                        daysAt1970 += 1;
                    }
                    // N2K sysTime is double in n2klib
                    double sysTime = (dt.hour() * 3600) + (dt.minute() * 60) + dt.second();
                    if(!isnan(daysAt1970) && !isnan(sysTime)){
                        //LOG_DEBUG(GwLog::LOG,"RTC time: %04d/%02d/%02d %02d:%02d:%02d",sensors.rtcTime.tm_year+1900,sensors.rtcTime.tm_mon+1, sensors.rtcTime.tm_mday, sensors.rtcTime.tm_hour, sensors.rtcTime.tm_min, sensors.rtcTime.tm_sec);
                        //LOG_DEBUG(GwLog::LOG,"Send PGN126992: %10d %10d",daysAt1970, (uint16_t)sysTime);
                        SetN2kPGN126992(N2kMsg,0,daysAt1970,sysTime,N2ktimes_LocalCrystalClock);
                        api->sendN2kMessage(N2kMsg);
                    }
                }
            }
            // Send date and time from software RTC (iRTC)
            if (iRTC_ready == true && RTC_ready == false && GPS_ready == false) {
                sensors.rtcTime = rtc.getTimeStruct();

                const short daysOfYear[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
                int year  = sensors.rtcTime.tm_year + 1900;
                int month = sensors.rtcTime.tm_mon;
                int day   = sensors.rtcTime.tm_mday;
                uint16_t switchYear = ((year - 1) - 1968) / 4 - ((year - 1) - 1900) / 100 + ((year - 1) - 1600) / 400;
                long daysAt1970 = (year - 1970) * 365L + switchYear + daysOfYear[month] + day - 1;

                // Leap day add if date is after Feb (i.e. month >= March)
                if (month >= 2 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))) {
                    daysAt1970 += 1;
                }
                double sysTime = sensors.rtcTime.tm_hour * 3600.0 + sensors.rtcTime.tm_min  * 60.0 + sensors.rtcTime.tm_sec;
                //LOG_DEBUG(GwLog::LOG, "iRTC time: %04d/%02d/%02d %02d:%02d:%02d", year, month + 1, day, sensors.rtcTime.tm_hour, sensors.rtcTime.tm_min, sensors.rtcTime.tm_sec);
                //LOG_DEBUG(GwLog::LOG,"Send PGN126992: %10d %10d",daysAt1970, (uint16_t)sysTime);
                SetN2kPGN126992(N2kMsg, 0, daysAt1970, sysTime, N2ktimes_LocalCrystalClock);
                api->sendN2kMessage(N2kMsg);
            }

        }

        // Send 1Wire data for all temperature sensors to N2K all 2s
        if (oneWire_ready && (now - starttime13 >= 2000)) {  // only ready if configured as DS18B20 and found
            starttime13 = now;
            // Read only one sensor per cycle (round robin) from the conversion started 2s ago
            int i = loopCounter % numberOfDevices;
            float tempC = ds18b20.getTempC(tempDevAddr[i]);  // Read temperature value in Celsius
            // Send to NMEA200 bus for each sensor with instance number
            if(tempC != DEVICE_DISCONNECTED_C){
                sensors.onewireTemp[i] = tempC; // Save values in SensorData
                LOG_DEBUG(GwLog::DEBUG,"DS18B20-%1d Temp: %.1f",i,tempC);
                SetN2kPGN130316(N2kMsg, 0, i, N2kts_OutsideTemperature, CToKelvin(tempC), N2kDoubleNA);
                api->sendN2kMessage(N2kMsg);
            }
            loopCounter++;
            ds18b20.requestTemperatures();  // Start next conversion for all sensors (non-blocking)
        }

        // Send supply voltage value to N2K all 1s
        if (intPowSensorOn && (now - starttime5 >= 1000)) {        
            starttime5 = now;
            float rawVoltage = 0;       // Default value
            #ifdef BOARD_OBP40S3
            sensors.batteryVoltage = 0; // If no sensor then zero voltage
            #endif
            #if defined(BOARD_OBP40S3)  && defined(VOLTAGE_SENSOR)
            rawVoltage = (float(analogRead(OBP_ANALOG0)) * 3.3 / 4096 + 0.53) * 2;   // Vin = 1/2 for OBP40
            sensors.batteryVoltage = rawVoltage * vslope + voffset; // Calibration
            #endif
            #ifdef BOARD_OBP60S3
            rawVoltage = (float(analogRead(OBP_ANALOG0)) * 3.3 / 4096 + 0.17) * 20;   // Vin = 1/20 for OBP60
            sensors.batteryVoltage = rawVoltage * vslope + voffset; // Calibration  
            #endif
            // Save new data in average array
            batV.reading(int16_t(sensors.batteryVoltage * 100));
            // Calculate the average values for different time lines from integer values
            sensors.batteryVoltage10 = batV.getAvg(10) / 100.0;
            sensors.batteryVoltage60 = batV.getAvg(60) / 100.0;
            sensors.batteryVoltage300 = batV.getAvg(300) / 100.0;
            #if BOARD_OBP40S3 && defined LIPO_ACCU_1200 && defined VOLTAGE_SENSOR
            // Polynomfit for LiPo capacity calculation for 3,7V LiPo accus, 0...100%
            sensors.batteryLevelLiPo = sensors.batteryVoltage60 * 203.8312 -738.1635;
            // Limiter
            if(sensors.batteryLevelLiPo > 100){
                sensors.batteryLevelLiPo = 100;
            }
            if(sensors.batteryLevelLiPo < 0){
                sensors.batteryLevelLiPo = 0;
            }
            // Charging detection
            float deltaV = sensors.batteryVoltage - sensors.batteryVoltage10;
            // Higher limits for lower voltages
            if(sensors.batteryVoltage10 < 4.0){
                if(deltaV > 0.045){
                    sensors.BatteryChargeStatus = 1;    // Charging active
                }
                if(deltaV < -0.04){
                    sensors.BatteryChargeStatus = 0;    // Discharging
                }
            }
            // Lower limits for higher voltages
            else{
                if(deltaV > 0.03){
                    sensors.BatteryChargeStatus = 1;    // Charging active
                }
                if(deltaV < -0.03){
                    sensors.BatteryChargeStatus = 0;    // Discharging
                }
            }
            // Charging stops by grater than 4,15V
            if(sensors.batteryVoltage10 > 4.15){
                sensors.BatteryChargeStatus = 0;        // Discharging
            }
            // Send to NMEA200 bus as instance 10
            if(!isnan(sensors.batteryVoltage)){
                SetN2kDCBatStatus(N2kMsg, 10, sensors.batteryVoltage, N2kDoubleNA, N2kDoubleNA, 0);
                api->sendN2kMessage(N2kMsg);
            }
            #endif
            #ifdef BOARD_OBP60S3
            // Send to NMEA200 bus
            if(!isnan(sensors.batteryVoltage)){
                SetN2kDCBatStatus(N2kMsg, 0, sensors.batteryVoltage, N2kDoubleNA, N2kDoubleNA, 1);
                api->sendN2kMessage(N2kMsg);
            }
            #endif
        }

        // Send data from environment sensor to N2K all 2s
        if (now - starttime6 >= 2000)
        {
            starttime6 = now;
            unsigned char TempSource = 2;       // Inside temperature
            unsigned char PressureSource = 0;   // Atmospheric pressure
            unsigned char HumiditySource = 0;   // Inside humidity
            if(envSensor == EnvSensor::BME280_RDY){
                sensors.airTemperature = bme280.readTemperature();
                sensors.airPressure = bme280.readPressure();
                sensors.airHumidity = bme280.readHumidity();
                // Send to NMEA200 bus
                if(!isnan(sensors.airTemperature)){
                    SetN2kPGN130312(N2kMsg, 0, 0,(tN2kTempSource) TempSource, CToKelvin(sensors.airTemperature), N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
                if(!isnan(sensors.airHumidity)){
                    SetN2kPGN130313(N2kMsg, 0, 0,(tN2kHumiditySource) HumiditySource, sensors.airHumidity, N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
                if(!isnan(sensors.airPressure)){
                    SetN2kPGN130314(N2kMsg, 0, 0, (tN2kPressureSource) PressureSource, sensors.airPressure);
                    api->sendN2kMessage(N2kMsg);
                }
            }
            else if(envSensor == EnvSensor::BMP280_RDY){
                sensors.airTemperature = bmp280.readTemperature();
                sensors.airPressure = bmp280.readPressure();
                // Send to NMEA200 bus
                if(!isnan(sensors.airTemperature)){
                    SetN2kPGN130312(N2kMsg, 0, 0,(tN2kTempSource) TempSource, CToKelvin(sensors.airTemperature), N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
                if(!isnan(sensors.airPressure)){
                    SetN2kPGN130314(N2kMsg, 0, 0, (tN2kPressureSource) PressureSource, sensors.airPressure);
                    api->sendN2kMessage(N2kMsg);
                }
            }
            else if(envSensor == EnvSensor::BMP180_RDY){
                sensors.airTemperature = bmp085.readTemperature();
                sensors.airPressure = bmp085.readPressure();
                // Send to NMEA200 bus
                if(!isnan(sensors.airTemperature)){
                    SetN2kPGN130312(N2kMsg, 0, 0,(tN2kTempSource) TempSource, CToKelvin(sensors.airTemperature), N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
                if(!isnan(sensors.airPressure)){
                    SetN2kPGN130314(N2kMsg, 0, 0, (tN2kPressureSource) PressureSource, sensors.airPressure);
                    api->sendN2kMessage(N2kMsg);
                }
            }
            else if(envSensor == EnvSensor::SHT21_RDY){
                sensors.airHumidity = sht21.readCompensatedHumidity();
                sensors.airTemperature = sht21.readTemperature();
                // Send to NMEA200 bus
                if(!isnan(sensors.airTemperature)){
                    SetN2kPGN130312(N2kMsg, 0, 0,(tN2kTempSource) TempSource, CToKelvin(sensors.airTemperature), N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
                if(!isnan(sensors.airHumidity)){
                    SetN2kPGN130313(N2kMsg, 0, 0,(tN2kHumiditySource) HumiditySource, sensors.airHumidity, N2kDoubleNA);
                    api->sendN2kMessage(N2kMsg);
                }
            }                
        }

        // Send rotation angle to N2K all 500ms
        if (now - starttime7 >= 500)
        {
            starttime7 = now;
            double rotationAngle=0;
            if(AS5600_ready && as5600.detectMagnet() == 1){
                rotationAngle = as5600.getRawAngle() * 0.087;       // 0...4095 segments = 0.087 degree
                // Offset correction
                if(rotoffset >= 0){
                    rotationAngle = rotationAngle + rotoffset;
                    rotationAngle = int(rotationAngle) % 360;
                }
                else{
                    rotationAngle = rotationAngle + 360 + rotoffset;
                    rotationAngle = int(rotationAngle) % 360;
                }
                // Send to NMEA200 bus as rudder angle values
                if(!isnan(rotationAngle) && rotFunction == RotFunction::Rudder){
                    double rudder = rotationAngle - 180;            // Center position is 180°
                    // Rudder limits to +/-45°
                    if(rudder < -45){
                        rudder = -45;
                    }
                    if(rudder > 45){
                        rudder = 45;
                    }
                    SetN2kRudder(N2kMsg, DegToRad(rudder), 0, N2kRDO_NoDirectionOrder, PI);
                    api->sendN2kMessage(N2kMsg);
                }
                // Send to NMEA200 bus as wind angle values
                if(!isnan(rotationAngle) && rotFunction == RotFunction::Wind){
                    SetN2kWindSpeed(N2kMsg, 1, 0, DegToRad(rotationAngle), N2kWind_Apprent);
                    api->sendN2kMessage(N2kMsg);
                }
                // Send to NMEA200 bus as trim angle values in [%]
                if(!isnan(rotationAngle) && rotFunction == RotFunction::Trim){   // Mast, Keel, Trim, Boom
                    int trim = rotationAngle * 100 / 360;           // 0...360° -> 0...100%
                    SetN2kTrimTab(N2kMsg, trim, trim);
                    api->sendN2kMessage(N2kMsg);
                }
                sensors.rotationAngle = DegToRad(rotationAngle);    // Data take over to page
                sensors.validRotAngle = true;                       // Valid true, magnet present
            }
            else{
                sensors.rotationAngle = 0;      // Center position 0°
                sensors.validRotAngle = false;  // Valid false, magnet missing
            }    
        }

        // Send battery power value to N2K all 1s
        if (powSensor1On && (now - starttime8 >= 1000)){
            starttime8 = now;
            if(powBattery.ready){   // only true if configured as INA226 and found
                powBattery.read(sensors.batteryVoltage, sensors.batteryCurrent);
                // Save actual values in average arrays as integer values
                batV.reading(int16_t(sensors.batteryVoltage * 100));
                batC.reading(int16_t(sensors.batteryCurrent * 10));
                // Calculate the average values for different time lines from integer values
                sensors.batteryVoltage10 = batV.getAvg(10) / 100.0;
                sensors.batteryVoltage60 = batV.getAvg(60) / 100.0;
                sensors.batteryVoltage300 = batV.getAvg(300) / 100.0;
                sensors.batteryCurrent10 = batC.getAvg(10) / 10.0;
                sensors.batteryCurrent60 = batC.getAvg(60) / 10.0;
                sensors.batteryCurrent300 = batC.getAvg(300) / 10.0;
                sensors.batteryPower10 = sensors.batteryVoltage10 * sensors.batteryCurrent10;
                sensors.batteryPower60 = sensors.batteryVoltage60 * sensors.batteryCurrent60;
                sensors.batteryPower300 = sensors.batteryVoltage300 * sensors.batteryCurrent300;
                sensors.batteryPower = sensors.batteryVoltage * sensors.batteryCurrent;  // Calculated power value (more stable)
            }
            // Send battery live data to NMEA200 bus
            if(!isnan(sensors.batteryVoltage) && !isnan(sensors.batteryCurrent)){
                SetN2kDCBatStatus(N2kMsg, 0, sensors.batteryVoltage, sensors.batteryCurrent, N2kDoubleNA, 1);
                api->sendN2kMessage(N2kMsg);
            }
        }

        // Send solar power value to N2K all 1s
        if (powSensor2On && (now - starttime9 >= 1000)){
            starttime9 = now;
            if(powSolar.ready){   // only true if configured as INA226 and found
                powSolar.read(sensors.solarVoltage, sensors.solarCurrent);
                // Calculate power value
                sensors.solarPower = sensors.solarVoltage * sensors.solarCurrent; // more stable
            }
            // Send solar live data to NMEA200 bus
            if(!isnan(sensors.solarVoltage) && !isnan(sensors.solarCurrent)){
                SetN2kDCBatStatus(N2kMsg, 1, sensors.solarVoltage, sensors.solarCurrent, N2kDoubleNA, 1);
                api->sendN2kMessage(N2kMsg);
            }
        }

        // Send generator power value to N2K all 1s
        if (powSensor3On && (now - starttime10 >= 1000)){
            starttime10 = now;
            if(powGenerator.ready){   // only true if configured as INA226 and found
                powGenerator.read(sensors.generatorVoltage, sensors.generatorCurrent);
                // Calculate power value
                sensors.generatorPower = sensors.generatorVoltage * sensors.generatorCurrent; // more stable
            }
            // Send generator live data to NMEA200 bus
            if(!isnan(sensors.generatorVoltage) && !isnan(sensors.generatorCurrent)){
                SetN2kDCBatStatus(N2kMsg, 2, sensors.generatorVoltage, sensors.generatorCurrent, N2kDoubleNA, 1);
                api->sendN2kMessage(N2kMsg);
            }
        }

        shared->setSensorData(sensors);
    }
    vTaskDelete(NULL);
}

void createSensorTask(SharedData *shared){
    xTaskCreatePinnedToCore(sensorTask, "readSensors", 7168, shared, 3, NULL, 1);
}
#endif
