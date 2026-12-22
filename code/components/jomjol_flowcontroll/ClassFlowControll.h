#pragma once

#ifndef CLASSFLOWCONTROLL_H
#define CLASSFLOWCONTROLL_H

#include <string>
#include <mutex>
#include <atomic>

#include "ClassFlow.h"
#include "ClassFlowTakeImage.h"
#include "ClassFlowAlignment.h"
#include "ClassFlowCNNGeneral.h"
#include "ClassFlowPostProcessing.h"
#ifdef ENABLE_MQTT
	#include "ClassFlowMQTT.h"
#endif //ENABLE_MQTT
#ifdef ENABLE_INFLUXDB
	#include "ClassFlowInfluxDB.h"
	#include "ClassFlowInfluxDBv2.h"
#endif //ENABLE_INFLUXDB
#ifdef ENABLE_WEBHOOK
	#include "ClassFlowWebhook.h"
#endif //ENABLE_WEBHOOK
#include "ClassFlowCNNGeneral.h"

// aktstatus (and MQTT .../status) after a round whose capture gave no picture (rest of the round skipped), in place
// of "Flow finished": the round ended as well (isFlowIdle()), but nothing was read or published. The TakeImage step
// may give a reason instead (FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX, ClassFlowTakeImage.h), e.g. "No camera image (shared
// PSRAM in use for TakeImage (cutref))"
#define FLOW_STATUS_FINISHED "Flow finished"
#define FLOW_STATUS_NO_CAMERA_IMAGE "No camera image (round skipped)"

class ClassFlowControll :
    public ClassFlow
{
protected:
	std::vector<ClassFlow*> FlowControll;
	ClassFlowPostProcessing* flowpostprocessing;
	ClassFlowAlignment* flowalignment;	
	ClassFlowCNNGeneral* flowanalog;
	ClassFlowCNNGeneral* flowdigit;
//	ClassFlowDigit* flowdigit;
	ClassFlowTakeImage* flowtakeimage;
	ClassFlow* CreateClassFlow(std::string _type);

	bool AutoStart;
	float AutoInterval;
	void SetInitialParameter(void);	
	// The flow's state: written by the flow task (doFlow(), InitFlow(), setActStatus()) and by InitFlow() run from
	// the /doinit handler (web server task), read by the web server tasks. Only through setStatus() / getActStatus() /
	// getActStatusWithTime(), which copy them under statusMutex (held for the copy only: no other lock or call
	// inside, so no deadlock).
	std::string aktstatusWithTime;
	std::string aktstatus;
	mutable std::mutex statusMutex;
	void setStatus(const std::string &status, const std::string &statusWithTime);
	int aktRunNr;
	int skippedRoundsInRow = 0;	// rounds in a row without a camera image (doFlow(): one line at the start and end of a streak)
	std::atomic<bool> roundWithImageDone{false};	// a round with a camera image has ended since boot (/value?full)
	#ifdef ENABLE_MQTT
	void publishNoCameraImageError(const std::string &text);	// skipped round: its status on the MQTT error topics
	#endif //ENABLE_MQTT

public:
	bool SetupModeActive;

	void InitFlow(std::string config);
	bool doFlow(string time);
	void doFlowTakeImageOnly(string time);
	bool getStatusSetupModus(){return SetupModeActive;};
	string getReadout(bool _rawvalue, bool _noerror, int _number);
	string getReadoutAll(int _type);	
	bool UpdatePrevalue(std::string _newvalue, std::string _numbers, bool _extern);
	string GetPrevalue(std::string _number = "");	
	bool ReadParameter(FILE* pfile, string& aktparamgraph);	
	string getJSON();
	const std::vector<NumberPost*> &getNumbers();
	string getNumbersName();

	string TranslateAktstatus(std::string _input);

	#ifdef ALGROI_LOAD_FROM_MEM_AS_JPG
	void DigitDrawROI(CImageBasis *_zw);
	void AnalogDrawROI(CImageBasis *_zw);
	#endif

	esp_err_t GetJPGStream(std::string _fn, httpd_req_t *req);
	esp_err_t SendRawJPG(httpd_req_t *req);

	std::string doSingleStep(std::string _stepname, std::string _host);

	bool getIsAutoStart();
	void setAutoStartInterval(long &_interval);

	// Copies, taken under the status lock (the flow task changes the status while the web server reads it)
	std::string getActStatusWithTime() const;
	std::string getActStatus() const;
	void setActStatus(std::string _aktstatus);
	// true between rounds: the last round ended ("Flow finished", or FLOW_STATUS_NO_CAMERA_IMAGE / a reason starting
	// with FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX when its capture gave no picture and the rest of the round was skipped)
	bool isFlowIdle(void) const;
	// The same test on a status copy (getActStatus()), so one copy answers both
	static bool isIdleStatus(const std::string &status);
	// true once a round with a camera image has ended (since boot); false while every round so far was skipped
	bool hadRoundWithImage(void) { return roundWithImageDone.load(); }

	std::vector<HTMLInfo*> GetAllDigit();
	std::vector<HTMLInfo*> GetAllAnalog();	

	t_CNNType GetTypeDigit();
	t_CNNType GetTypeAnalog();
	
	#ifdef ENABLE_MQTT
	bool StartMQTTService();
	#endif //ENABLE_MQTT

	string name(){return "ClassFlowControll";};
};

#endif



