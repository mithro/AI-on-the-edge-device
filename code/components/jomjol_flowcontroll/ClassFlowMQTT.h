#ifdef ENABLE_MQTT

#pragma once

#ifndef CLASSFFLOWMQTT_H
#define CLASSFFLOWMQTT_H

#include "ClassFlow.h"

#include "ClassFlowPostProcessing.h"

#include <string>

class ClassFlowMQTT :
    public ClassFlow
{
protected:
    std::string uri, topic, topicError, clientname, topicRate, topicTimeStamp, topicUptime, topicFreeMem;
    std::string OldValue;
	ClassFlowPostProcessing* flowpostprocessing;  
    std::string user, password; 
    std::string caCertFilename, clientCertFilename, clientKeyFilename;
    bool validateServerCert;
    bool SetRetainFlag;
    int keepAlive; // Seconds
    float roundInterval; // Minutes
    std::string maintopic, domoticzintopic; 
    bool roundErrorPublished = false; // PublishRoundError() wrote the error topics: the next doFlow() overwrites them
	void SetInitialParameter(void);        
    void handleIdx(string _decsep, string _value);   

public:
    ClassFlowMQTT();
    ClassFlowMQTT(std::vector<ClassFlow*>* lfc);
    ClassFlowMQTT(std::vector<ClassFlow*>* lfc, ClassFlow *_prev);

    bool Start(float AutoInterval);

    bool ReadParameter(FILE* pfile, string& aktparamgraph);
    bool doFlow(string time);
    // A round that ended before this step (no camera image, ClassFlowControll::doFlow()): text to each number's error
    // topic (<main topic>[/<number>]/error, as doFlow() and MQTTWithoutFlow use, so the Home Assistant "Problem"
    // sensors show it). The next doFlow() publishes each number's own error text over it ("no error" when the reading
    // is fine; "no error" too where the post-processing left no text).
    void PublishRoundError(const std::string &text);
    string name(){return "ClassFlowMQTT";};
};
#endif //CLASSFFLOWMQTT_H
#endif //ENABLE_MQTT