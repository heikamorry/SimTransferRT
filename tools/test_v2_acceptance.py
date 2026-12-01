from copy import deepcopy
import unittest
from v2_acceptance import build_acceptance

def reports():
    ledger={'count':'2','id_sum':'3','crc_sum':'7','stamp_sum':'9'}
    sender={'protocol_version':2,'run_id':'paired','local_port':5500,'config':{'bind_ip':'127.0.0.1'},'modules':{'1':{'built':2,'ledger':ledger}}}
    receiver={'protocol_version':2,'run_id':'paired','endpoint':['127.0.0.1',5500],'modules':{'1':{'completed':2,'consumed':2,'business_errors':0,'ledger':deepcopy(ledger),
        'nack_rounds':3,'retry_intervals':{'count':2,'min_us':10000,'max_us':10000},'request_lateness':{'count':3,'max_us':0}}}}
    return sender,receiver

def verdict(sender,receiver,identifier):
    return next(row['status'] for row in build_acceptance(sender,receiver)['acceptance'] if row['id']==identifier and row['module_id']==1)

# 用成对的收发报告验证各项验收结论要求的证据，包括端点匹配、业务消费以及重试时序。
class V2AcceptanceEvidenceTests(unittest.TestCase):
    def test_complete_evidence(self):
        s,r=reports()
        for identifier in ('joint_delivery','consumer_delivery','receiver_retry_timing'):self.assertEqual(verdict(s,r,identifier),'pass')
    def test_ledger_count_cannot_hide_independent_count_mismatch(self):
        s,r=reports();r['modules']['1']['completed']=1
        self.assertEqual(verdict(s,r,'joint_delivery'),'fail')
        s,r=reports();s['modules']['1']['built']=3
        self.assertEqual(verdict(s,r,'joint_delivery'),'fail')
    def test_missing_or_invalid_measurement_never_passes(self):
        for bad in (-1,True,'NaN',str(2**64),1.5):
            s,r=reports();s['modules']['1']['ledger']['count']=bad;r['modules']['1']['ledger']['count']=bad
            self.assertEqual(verdict(s,r,'joint_delivery'),'not_tested')
        s,r=reports();del r['modules']['1']['business_errors']
        self.assertEqual(verdict(s,r,'consumer_delivery'),'not_tested')
    def test_endpoint_and_run_identity(self):
        s,r=reports();r['endpoint'][1]=5501
        self.assertEqual(verdict(s,r,'joint_delivery'),'fail')
        s,r=reports();r['endpoint'][0]='192.0.2.1'
        self.assertEqual(verdict(s,r,'joint_delivery'),'fail')
        s,r=reports();del r['endpoint']
        self.assertEqual(verdict(s,r,'joint_delivery'),'not_tested')
        s,r=reports();r['run_id']='other'
        self.assertEqual(verdict(s,r,'joint_delivery'),'not_tested')
    # 构造同时含有过早和较晚重试的分布，确保只查看最大值时会漏掉的违规仍可被检出。
    def test_early_retry_cannot_hide_behind_maximum(self):
        s,r=reports();r['modules']['1']['retry_intervals']['min_us']=9000
        self.assertEqual(verdict(s,r,'receiver_retry_timing'),'fail')
        s,r=reports();del r['modules']['1']['retry_intervals']['min_us']
        self.assertEqual(verdict(s,r,'receiver_retry_timing'),'not_tested')
    def test_request_statistics_must_cover_all_rounds(self):
        s,r=reports();r['modules']['1']['request_lateness']['count']=2
        self.assertEqual(verdict(s,r,'receiver_retry_timing'),'fail')
    def test_first_request_lateness_without_another_round(self):
        s,r=reports()
        stats=r['modules']['1']
        stats.update(nack_rounds=1, request_lateness={'count':1,'max_us':3581},
                     retry_intervals={'count':0,'min_us':None,'max_us':0})
        self.assertEqual(verdict(s,r,'receiver_retry_timing'),'fail')
        self.assertEqual(verdict(s,r,'receiver_request_lateness'),'fail')
        self.assertEqual(verdict(s,r,'receiver_retry_interval'),'not_tested')
        stats['request_lateness']['max_us']=0
        self.assertEqual(verdict(s,r,'receiver_request_lateness'),'pass')
        self.assertEqual(verdict(s,r,'receiver_retry_timing'),'not_tested')
    def test_protocol_delivery_does_not_hide_business_failure(self):
        s,r=reports();r['modules']['1'].update(consumed=1,business_errors=1)
        self.assertEqual(verdict(s,r,'joint_delivery'),'pass')
        self.assertEqual(verdict(s,r,'consumer_delivery'),'fail')
    def test_no_hardware_or_display_success_inferred(self):
        s,r=reports();result=build_acceptance(s,r)
        for row in result['acceptance']:
            if row['id'] in ('hardware_time','wire_departure','display','status_immediate'):self.assertEqual(row['status'],'not_tested')

if __name__=='__main__':unittest.main()
