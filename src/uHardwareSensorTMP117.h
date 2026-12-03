#pragma once

#include "uTypedef.h"
#include "Particle.h"
#include "uHardwareI2C.h"

// hardware constants
#define TEMPERATUER_SENSOR_I2C_ADDRESS 0x48

// TMP117: high precision temperature sensor with 1 wire (I2C) comms
// supports a user calibration offset that is stored in the TMP117's own EEPROM
// (so the calibration stays with the temperature board, not the controller)
class ThardwareSensorTMP117 : public ThardwareI2C
{

public:
    // enumerations
    sdds_enum(___, calibrate, clear) ToffsetAction;
    sdds_enum(none, noTrueTemp, failedConnect, failedRead, failedWrite, eepromBusy, failedVerify) ToffsetError;

private:
    // registers
    static constexpr uint8_t FtempRegister = 0x00;         // temperature result register
    static constexpr uint8_t FeepromUnlockRegister = 0x04; // EEPROM unlock register (EUN = bit 15, EEPROM_Busy = bit 14)
    static constexpr uint8_t FtempOffsetRegister = 0x07;   // temperature offset register (EEPROM backed)

    // EEPROM unlock register bits
    static constexpr uint16_t FeepromUnlock = 0x8000; // EUN bit: writes to programmable registers also program the EEPROM
    static constexpr uint16_t FeepromLock = 0x0000;   // lock again: writes only affect the volatile registers
    static constexpr uint16_t FeepromBusy = 0x4000;   // EEPROM_Busy flag

    // EEPROM programming timing (datasheet: ~7 ms programming time)
    static constexpr uint16_t FeepromWaitMs = 8;     // initial wait before polling the busy flag
    static constexpr uint16_t FeepromTimeoutMs = 50; // max time to wait for programming to finish

    // calculation constants
    static constexpr dtypes::float32 FtempCelsiusPerBit = 0.0078125f; // 7.8125 m Celsius per LSB (same for offset)

    // whether the offset register has been read since the last (re)connect
    bool FoffsetKnown = false;

    // low level interactions with the chip via I2C

    /**
     * @brief read a register value (2 bytes = uint16)
     * @return error code from Wire.endTransmission() or custom error code 0xff if request failed
     */
    uint8_t readRegister(uint8_t _register, uint16_t *_value)
    {
        uint8_t transmitCode = SYSTEM_ERROR_NONE;
        // lock for thread safety
        WITH_LOCK(Wire)
        {
            Wire.beginTransmission(Fi2cAddress);
            Wire.write(_register); // flag register for reading
            // false = keep connection alive instead of stop
            transmitCode = Wire.endTransmission(false);

            // if it worked, request the uint8_t data
            if (transmitCode != SYSTEM_ERROR_NONE)
                return transmitCode;

            const uint8_t bytesRequested = 2;
            uint8_t request = Wire.requestFrom(Fi2cAddress, bytesRequested);
            if (request != bytesRequested && Wire.available())
                // custom error: did not receive the expected number of bytes
                return 0xff;

            uint8_t msb = Wire.read();
            uint8_t lsb = Wire.read();
            *_value = (uint16_t)((msb << 8) | lsb);
        }
        return SYSTEM_ERROR_NONE;
    }

    /**
     * @brief write a register value (2 bytes = uint16, MSB first)
     * @return error code from Wire.endTransmission()
     */
    uint8_t writeRegister(uint8_t _register, uint16_t _value)
    {
        uint8_t transmitCode = SYSTEM_ERROR_NONE;
        // lock for thread safety
        WITH_LOCK(Wire)
        {
            Wire.beginTransmission(Fi2cAddress);
            Wire.write(_register);
            Wire.write(static_cast<uint8_t>(_value >> 8));   // msb
            Wire.write(static_cast<uint8_t>(_value & 0xff)); // lsb
            transmitCode = Wire.endTransmission();
        }
        return transmitCode;
    }

    // convert raw signal to celsius
    static dtypes::float32 rawToC(uint16_t _raw)
    {
        int16_t raw_signed = static_cast<int16_t>(_raw);
        return static_cast<dtypes::float32>(raw_signed) * FtempCelsiusPerBit;
    }

    // read the offset register into offset_C
    bool readOffset()
    {
        uint16_t raw = 0;
        if (readRegister(FtempOffsetRegister, &raw) != SYSTEM_ERROR_NONE)
            return false;
        offset_C = rawToC(raw);
        FoffsetKnown = true;
        return true;
    }

    /**
     * @brief program a new offset into the TMP117 EEPROM (and the volatile register)
     * sequence (datasheet): unlock EEPROM (EUN), write register (programs EEPROM), wait for EEPROM_Busy to clear, lock EEPROM;
     * then write the volatile register again with the EEPROM locked so the new offset applies right away
     * (avoids the I2C general-call reset, which would also hit other devices on the bus), and read back to verify
     */
    ToffsetError::e programOffset(int16_t _offsetRaw)
    {
        uint16_t value = static_cast<uint16_t>(_offsetRaw);

        // unlock EEPROM and program the offset
        if (writeRegister(FeepromUnlockRegister, FeepromUnlock) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedWrite;
        if (writeRegister(FtempOffsetRegister, value) != SYSTEM_ERROR_NONE)
        {
            writeRegister(FeepromUnlockRegister, FeepromLock);
            return ToffsetError::failedWrite;
        }

        // wait for the EEPROM programming to finish
        delay(FeepromWaitMs);
        unsigned long start = millis();
        uint16_t unlockReg = FeepromBusy;
        while (true)
        {
            if (readRegister(FeepromUnlockRegister, &unlockReg) != SYSTEM_ERROR_NONE)
            {
                writeRegister(FeepromUnlockRegister, FeepromLock);
                return ToffsetError::failedRead;
            }
            if ((unlockReg & FeepromBusy) == 0)
                break;
            if (millis() - start > FeepromTimeoutMs)
            {
                writeRegister(FeepromUnlockRegister, FeepromLock);
                return ToffsetError::eepromBusy;
            }
            delay(1);
        }

        // lock the EEPROM again
        if (writeRegister(FeepromUnlockRegister, FeepromLock) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedWrite;

        // make sure the volatile register holds the new value
        if (writeRegister(FtempOffsetRegister, value) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedWrite;

        // verify
        uint16_t readBack = 0;
        if (readRegister(FtempOffsetRegister, &readBack) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedRead;
        if (readBack != value)
            return ToffsetError::failedVerify;

        offset_C = rawToC(readBack);
        FoffsetKnown = true;
        return ToffsetError::none;
    }

    // calibrate the offset so the current reading matches trueTemp_C
    ToffsetError::e calibrateOffset()
    {
        if (trueTemp_C.isNan())
            return ToffsetError::noTrueTemp;

        // current offset (the temperature result already includes it)
        uint16_t offsetRaw = 0;
        if (readRegister(FtempOffsetRegister, &offsetRaw) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedRead;

        // current temperature reading
        uint16_t tempRaw = 0;
        if (readRegister(FtempRegister, &tempRaw) != SYSTEM_ERROR_NONE)
            return ToffsetError::failedRead;

        // new offset = current offset + (true - measured), in LSB units, clamped to int16
        dtypes::float32 correctionLsb = (trueTemp_C.value() - rawToC(tempRaw)) / FtempCelsiusPerBit;
        int32_t newOffset = static_cast<int32_t>(static_cast<int16_t>(offsetRaw)) + static_cast<int32_t>(roundf(correctionLsb));
        if (newOffset > INT16_MAX)
            newOffset = INT16_MAX;
        else if (newOffset < INT16_MIN)
            newOffset = INT16_MIN;

        return programOffset(static_cast<int16_t>(newOffset));
    }

    // I2C read function
    virtual bool read() override
    {
        if (status != enums::TconStatus::connected)
        {
            // (re)connecting --> could be a different temperature board, re-read the offset
            FoffsetKnown = false;
            if (!connect())
                return false;
        }

        uint16_t raw = 0;
        if (readRegister(FtempRegister, &raw) != SYSTEM_ERROR_NONE)
            return false;

        temperature_C = rawToC(raw);

        // read the calibration offset once per connection
        if (!FoffsetKnown)
            readOffset();

        return true;
    }

public:
    // sdds vars
    sdds_var(Tfloat32, temperature_C, sdds::opt::readonly, Tfloat32::nan());
    sdds_var(Tfloat32, offset_C, sdds::opt::readonly, Tfloat32::nan());   // calibration offset stored in the TMP117 (already included in temperature_C)
    sdds_var(Tfloat32, trueTemp_C, sdds::opt::nothing, Tfloat32::nan()); // the true current temperature (enter before offsetAction=calibrate)
    sdds_var(ToffsetAction, offsetAction);                                // calibrate: set offset so temperature_C matches trueTemp_C, clear: remove offset
    sdds_var(ToffsetError, offsetError, sdds::opt::readonly);             // result of the last offset action

    // constructor
    ThardwareSensorTMP117()
    {
        on(offsetAction)
        {
            if (offsetAction == ToffsetAction::___)
                return;

            ToffsetError::e result = ToffsetError::none;
            if (status != enums::TconStatus::connected && !connect())
                result = ToffsetError::failedConnect;
            else if (offsetAction == ToffsetAction::calibrate)
                result = calibrateOffset();
            else if (offsetAction == ToffsetAction::clear)
                result = programOffset(0);

            if (result == ToffsetError::none)
            {
                // the true temperature has been used, require a new entry for the next calibration
                if (!trueTemp_C.isNan())
                    trueTemp_C = Tfloat32::nan();
                Log.info("TMP117 offset set to %.4f C", offset_C.value());
            }
            else
                Log.warn("TMP117 offset action failed (error %d)", static_cast<int>(result));

            if (offsetError != result)
                offsetError = result;
            offsetAction = ToffsetAction::___;
        };
    }

    // default i2c address in init
    void init(uint8_t _i2cAddress = TEMPERATUER_SENSOR_I2C_ADDRESS)
    {
        ThardwareI2C::init(_i2cAddress);
    }
};
