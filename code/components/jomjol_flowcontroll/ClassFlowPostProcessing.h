#pragma once

#ifndef CLASSFFLOWPOSTPROCESSING_H
#define CLASSFFLOWPOSTPROCESSING_H

#include "ClassFlow.h"
#include "ClassFlowTakeImage.h"
#include "ClassFlowCNNGeneral.h"
#include "ClassFlowDefineTypes.h"

#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <ctime>

class ClassFlowPostProcessing :
    public ClassFlow
{
protected:
    bool UpdatePreValueINI;

    int PreValueAgeStartup; 
    bool ErrorMessage;
	
    ClassFlowCNNGeneral* flowAnalog;
    ClassFlowCNNGeneral* flowDigit;    

    string FilePreValue;            // old prevalue.ini, only read for a one-time import into NVS

    // Last value text and timestamp stored in NVS per number name (avoids unchanged writes).
    std::map<std::string, std::pair<std::string, time_t>> PreValueSaved;

    // SetPreValue() runs in the HTTP and MQTT tasks while the flow task may be in doFlow() or
    // SavePreValue(): this guards NUMBERS' prevalue fields, PreValueSaved, UpdatePreValueINI
    // and the NVS writes. Recursive, because SetPreValue() and doFlow() call SavePreValue().
    std::recursive_mutex PreValueMutex;

    ClassFlowTakeImage *flowTakeImage;

    bool LoadPreValue(void);
    bool LoadPreValueINI(void);
    int LoadPreValueNVS(void);
    bool SavePreValueLocked(void);
    void ApplyLoadedPreValue(int j, const std::string &_zwtime, const std::string &_zwvalue);
    void DecidePendingPreValueAge(int j, time_t _now);
    string ShiftDecimal(string in, int _decShift);

    string ErsetzteN(string, double _prevalue);
    float checkDigitConsistency(double input, int _decilamshift, bool _isanalog, double _preValue);

    void InitNUMBERS();
	
    void handleDecimalSeparator(string _decsep, string _value);
    void handleMaxRateValue(string _decsep, string _value);
    void handleDecimalExtendedResolution(string _decsep, string _value); 
    void handleMaxRateType(string _decsep, string _value);
    void handleAnalogToDigitTransitionStart(string _decsep, string _value);
    void handleAllowNegativeRate(string _decsep, string _value);
    void handleIgnoreLeadingNaN(string _decsep, string _value);
    void handleChangeRateThreshold(string _decsep, string _value);
    void handlecheckDigitIncreaseConsistency(std::string _decsep, std::string _value);

    void WriteDataLog(int _index);

public:
    bool PreValueUse;
    std::vector<NumberPost*> NUMBERS;

    ClassFlowPostProcessing(std::vector<ClassFlow*>* lfc, ClassFlowCNNGeneral *_analog, ClassFlowCNNGeneral *_digit);
    virtual ~ClassFlowPostProcessing(){};
    bool ReadParameter(FILE* pfile, string& aktparamgraph);
    bool doFlow(string time);
    string getReadout(int _number);
    string getReadoutParam(bool _rawValue, bool _noerror, int _number = 0);
    string getReadoutError(int _number = 0);
    string getReadoutRate(int _number = 0);
    string getReadoutTimeStamp(int _number = 0);
    void SavePreValue();
    string getJsonFromNumber(int i, std::string _lineend);
    string GetPreValue(std::string _number = "");
    bool SetPreValue(double zw, string _numbers, bool _extern = false);

    std::string GetJSON(std::string _lineend = "\n");
    std::string getNumbersName();

    void UpdateNachkommaDecimalShift();

    std::vector<NumberPost*>* GetNumbers(){return &NUMBERS;};

    string name(){return "ClassFlowPostProcessing";};
};

#endif //CLASSFFLOWPOSTPROCESSING_H
