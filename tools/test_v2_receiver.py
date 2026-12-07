import unittest
import struct
from v2_protocol import *
from v2_receiver import Receiver,crc16,decode_bx,decode_ndi_payload
from v2_acceptance import build_acceptance

def sample_bx():
    body=b'\x03'+bytes([1,1])+struct.pack('<8fII',1,0,0,0,10,20,30,.2,0,8)+bytes([2,2])+struct.pack('<II',0,8)+bytes([3,4])+b'\0\0'
    h=struct.pack('<HH',0xa5c4,len(body));return h+struct.pack('<H',crc16(h))+body+struct.pack('<H',crc16(body))

class V2ReceiverTests(unittest.TestCase):
    def receiver(self):return Receiver(verify_bx=False)
    def test_ndi_status_and_handle_binding_after_reassembly(self):
        # 末条 BX 有 Valid/Missing/Disabled 三种记录；本例只给句柄 2 与 3 关联角色。
        codes = bytes([1, 0, 1, 2, 1, 2, 3])
        bx = sample_bx()
        payload = codes + b'HM\x02\x00\x03\x01\x02\x02' + bx*26
        receiver = Receiver()
        for i in range((len(payload)-1)//STEP, 0, -1):
            receiver.receive(encode_data(1, 1, 100, payload, i), 100)
        self.assertIsNone(receiver.latest[1])
        receiver.receive(encode_data(1, 1, 100, payload, 0, True), 101)
        business = receiver.latest[1]['business']
        self.assertEqual(list(business['frame_status'].values()), list(codes))
        self.assertEqual([x.get('catheter_role') for x in business['tools']], [None, 'CS', 'PFA'])
        self.assertNotIn('position_mm', business['tools'][1])
        for received, original in zip(decode_ndi_payload(codes+bx)['tools'], decode_bx(bx)['tools']):
            self.assertEqual(received['status_values'], [None]*7)
            self.assertEqual({k: received[k] for k in original}, original)
        receiver.receive(encode_data(1, 2, 101, bx, 0), 102)
        self.assertIsNone(receiver.latest[1]['business']['frame_status'])
        self.assertNotIn('catheter_role', receiver.latest[1]['business']['tools'][1])

    def test_per_handle_status_and_role_after_reassembly(self):
        bx = sample_bx()
        # 打乱条目顺序。句柄 1 和 3 都是 PFA，但各自的状态不同。
        prefix = (b'TS\x01\x03\x00' + bytes((3, 1, 0, 1, 1, 2, 3)) +
                  bytes((2, 2, 1, 2)) + bytes((1, 1, 1, 0, 0, 1, 0)))
        payload = prefix + bx*26
        receiver = Receiver()
        for i in reversed(range((len(payload) + STEP - 1)//STEP)):
            receiver.receive(encode_data(1, 1, 100, payload, i), 100)
        result = receiver.latest[1]['business']
        self.assertIsNone(result['frame_status'])
        tools = result['tools']
        self.assertEqual([t['catheter_role'] for t in tools], ['PFA', 'CS', 'PFA'])
        self.assertEqual(tools[0]['status_values'], [1, 0, None, None, 0, 1, 0])
        self.assertEqual(tools[1]['status_values'], [None, None, 1, 2, None, None, None])
        self.assertEqual(tools[2]['status_values'], [0, 1, None, None, 1, 2, 3])
        for tool in decode_ndi_payload(b'TS\x01\x00\x00' + bx)['tools']:
            self.assertEqual(tool['status_values'], [None]*7)
            self.assertNotIn('catheter_role', tool)

    def test_malformed_ndi_status_never_replaces_latest(self):
        bx = sample_bx()
        r = Receiver()
        r.receive(encode_data(1, 0, 0, bytes(7)+bx, 0), 0)
        malformed = [bytes(6), bytes(7), bytes(7)+bx[:-1], bytes(7)+bx+b'x',
                     bytes(7)+b'HM\x00\x00'+bx, bytes(7)+b'HM\x02',
                     bytes(7)+b'HM\x02\x00\x01\x02\x01\x01'+bx,
                     bytes(7)+b'HM\x01\x00\x01\x03'+bx, bytes(7)+b'HM\x01\x01'+bx]
        malformed.extend(prefix + bx for prefix in (
            b'TS\x02\x00\x00', b'TS\x01\x01\x01', b'TS\x01\x01\x00\x01\x03',
            b'TS\x01\x01\x00\x01\x02\x00\x03', b'TS\x01\x01\x00\x01\x02\x00',
            b'TS\x01\x02\x00' + bytes((1, 2, 0, 1))*2))
        for i, invalid in enumerate((2, 2, 2, 3, 3, 3, 4)):
            s = bytearray(7)
            s[i] = invalid
            malformed.append(bytes(s)+bx)
        for i, body in enumerate(malformed, 1):
            r.receive(encode_data(1, i, i, body, 0), i)
        self.assertEqual(r.stats[1]['business_errors'], len(malformed))
        self.assertEqual(r.latest[1]['frame_id'], 0)

    def test_crc16_independent_vectors(self):
        self.assertEqual(crc16(b''), 0)
        self.assertEqual(crc16(b'123456789'), 0xbb3d)
        self.assertEqual(crc16(b'OKAY'), 0xa896)

    # 把未完成帧以乱序送入，再推进窗口。淘汰应依据环形帧号的先后，而非对象插入先后。
    def test_reorder_evicts_oldest_frame_number_including_wrap(self):
        for newest in (6, 1):
            with self.subTest(newest=newest):
                r = self.receiver()
                payload = b'x' * 1437
                ids = [(newest-distance) & 0xffffffff for distance in (1, 2, 3, 4, 0)]
                for frame_id in ids:
                    r.receive(encode_data(2, frame_id, 10, payload, 0), 100)
                self.assertEqual(set(r.active[2]), set(ids) - {ids[3]})
                # 除已淘汰帧以外，仍在窗口内的未完成帧都应能补齐。
                for frame_id in reversed(ids[:3]):
                    r.receive(encode_data(2, frame_id, 10, payload, 1), 101)
                r.receive(encode_data(2, newest, 10, payload, 1), 102)
                self.assertEqual(r.stats[2]['completed'], 4)
                self.assertEqual(r.stats[2]['consumed'], 4)
                self.assertEqual(r.stats[2]['expired'], 1)
    def test_module_isolation_and_consumption(self):
        r=self.receiver();data=b'x'*1437
        r.receive(encode_data(1,1,100,data,0),100)
        r.receive(encode_data(2,1,100,b'ep',0),100)
        self.assertEqual(r.stats[2]['consumed'],1);self.assertEqual(r.stats[1]['completed'],0)
        self.assertFalse(r.poll(2099))
        n=r.poll(2100);self.assertEqual(decode_nack(n[0]),Nack(1,1,(1,)))
        r.receive(encode_data(1,1,100,data,1,True),2200)
        self.assertEqual(r.stats[1]['consumed'],1);self.assertFalse(r.poll(12100))
    def test_gap_immediate_and_three_rounds(self):
        r=self.receiver();r.receive(encode_data(1,7,1,b'x'*3000,1),100)
        n=r.poll(100);self.assertEqual(decode_nack(n[0]).indices,(0,))
        self.assertFalse(r.poll(10099));self.assertEqual(len(r.poll(10100)),1)
        self.assertFalse(r.poll(20099));self.assertEqual(len(r.poll(20100)),1)
        self.assertFalse(r.poll(30099));self.assertEqual(len(r.active[1]),1)
        self.assertFalse(r.poll(30100));self.assertEqual(r.stats[1]['expired'],1)
        self.assertEqual(r.retry_intervals[1].report()['max_us'],10000)
    def test_new_frame_tail_only_same_module(self):
        r=self.receiver();r.receive(encode_data(1,1,0,b'x'*1437,0),100)
        r.receive(encode_data(2,2,0,b'x',0),101);self.assertFalse(r.poll(101))
        r.receive(encode_data(1,2,1,b'x',0),102)
        self.assertEqual(decode_nack(r.poll(102)[0]).indices,(1,))
    def test_duplicate_conflict_and_late_no_rollback(self):
        r=self.receiver();p=encode_data(2,1,10,b'x'*1437,0);r.receive(p,0);r.receive(p,1)
        self.assertEqual(r.stats[2]['duplicates'],1)
        r.receive(encode_data(2,1,11,b'x'*1437,1),2);self.assertEqual(r.stats[2]['conflicts'],1)
        r.receive(encode_data(2,3,30,b'a',0),3)
        r.receive(encode_data(2,2,20,b'b',0),4)
        self.assertEqual(r.latest[2]['frame_id'],3);self.assertEqual(r.stats[2]['completed'],2)
    def test_wrap_status_and_buffer_bound(self):
        r=self.receiver()
        for fid in [0xfffffffe,0xffffffff,0,1]:r.receive(encode_data(2,fid,10,b'x',0),0)
        self.assertEqual(r.stats[2]['completed'],4);self.assertEqual(r.stats[2]['whole_missing'],0)
        for seq in [0xffffffff,0,0xffffffff,0]:r.receive(encode_status(seq,0,b''),0)
        self.assertEqual((r.status_applied,r.status_old),(2,2))
        for fid in range(2,20):r.receive(encode_data(2,fid,10,b'x'*1437,0),0)
        self.assertLessEqual(len(r.active[2]),4);self.assertLessEqual(len(r.retired[2]),32)
    def test_large_nack_split(self):
        r=self.receiver();r.receive(encode_data(2,1,0,b'x'*2097152,1460),0)
        packets=r.poll(0);self.assertEqual(len(packets),3)
        self.assertEqual(sum(len(decode_nack(p).indices) for p in packets),1460)
        self.assertEqual(r.stats[2]['nack_rounds'],1)
    def test_aurora_and_true_completion_clock(self):
        b=sample_bx();self.assertEqual([t['validity'] for t in decode_bx(b)['tools']],[1,2,4])
        r=Receiver(clock=lambda:150);r.receive(encode_data(1,1,90,b,0),100)
        self.assertEqual(r.latest[1]['host_completed_us'],150)
        self.assertEqual(r.completion[1].maximum,50)
        broken=bytearray(b);broken[-1]^=1;r.receive(encode_data(1,2,90,broken,0),200)
        self.assertEqual(r.stats[1]['business_errors'],1)
        self.assertEqual(r.stats[1]['completed'],2);self.assertEqual(r.stats[1]['consumed'],1)
    def test_report_and_joint_missing_evidence(self):
        r=self.receiver();r.receive(encode_data(2,1,3,b'x',0),0)
        report=r.report('test');report['endpoint']=['127.0.0.1',5500]
        sender={'protocol_version':2,'run_id':'test','local_port':5500,'modules':{'2':{'built':1,'ledger':report['modules']['2']['ledger']}}}
        result=build_acceptance(sender,report)
        rows=[x for x in result['acceptance'] if x['id']=='joint_delivery']
        self.assertEqual([x['status'] for x in rows],['not_tested','pass'])
        sender['run_id']='other';self.assertFalse(build_acceptance(sender,report)['paired'])
    # 让最新 NDI 帧在近期 EP 历史中选择时间最接近者，检验关联逻辑不会盲取最新 EP。
    def test_association_uses_nearest_history(self):
        r=self.receiver()
        for m,fid,ts in [(2,1,80000),(1,1,90000),(2,2,105000)]:
            r.receive(encode_data(m,fid,ts,b'x',0),100)
        a=r.report(now=100)['association']
        self.assertEqual((a['ep_frame_id'],a['delta_us']),(1,10000))
        self.assertTrue(a['available']);self.assertFalse(a['hardware_clock_verified'])
    def test_whole_missing_is_observed_gap_not_final_loss(self):
        r=self.receiver()
        for fid in (1,3,2):r.receive(encode_data(2,fid,100,b'x',0),fid)
        report=r.report()
        self.assertEqual(report['modules']['2']['whole_missing'],1)
        self.assertEqual(report['modules']['2']['completed'],3)
        self.assertEqual(report['modules']['2']['completed_ranges'],[[1,3]])
        self.assertIn('not final loss',report['whole_missing_definition'])

if __name__=='__main__':unittest.main()
