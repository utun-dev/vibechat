#!/usr/bin/env python3
"""Проверить CSV etcp_timeline или UTUN_MULTIPATH_DIAG и построить автономный HTML с графиками и исходными срезами."""
import argparse
import base64
import csv
import gzip
import json
import math
from pathlib import Path

from etcp_timeline import COUNTERS, FIELDS


def read_samples(path):
    """Проверить схему, учёт очередей и интервалы; неправильный CSV не превращать в правдоподобный график."""
    with path.open(newline="", encoding="utf-8") as source:
        reader = csv.DictReader(source)
        if not reader.fieldnames or len(set(reader.fieldnames)) != len(reader.fieldnames):
            raise ValueError("отсутствуют или повторяются заголовки CSV")
        live = "connection" in reader.fieldnames
        live_extra = set("pacing_blocks io_blocks selector_eligible selector_chosen safe_Bps safe_cwnd rx_ref_us rx_extra_us "
                         "rx_jitter_us rx_marks forward_rate_reason wait_reason wait_value wait_threshold".split())
        required = set(FIELDS) if live_extra.intersection(reader.fieldnames) else set(FIELDS) - live_extra
        if live and not required.issubset(reader.fieldnames):
            raise ValueError("нет обязательных полей среза etcp_timeline")
        previous = {}
        found = False
        for line, raw in enumerate(reader, 2):
            if None in raw or any(value is None for value in raw.values()):
                raise ValueError(f"строка {line}: число значений не соответствует заголовку")
            found = True
            if live:
                if any(raw[k] == "" for k in required if k not in ("forward_rate_reason", "wait_reason", "event", "last_event_us", "last_rtt_age_us")):
                    raise ValueError(f"строка {line}: отсутствует значение обязательного поля")
                row = {k: (v if k in ("peer", "connection", "phase", "event", "wait_reason", "forward_rate_reason") else None if v == "" else
                           float(v) if k.endswith("_kbps") else int(v)) for k, v in raw.items()}
                key = (row["connection"], row["generation"], row["epoch"])
                if (row["dt_us"] <= 0 or any(row[k] < 0 for k in COUNTERS if k in required) or
                    any(not math.isfinite(row[k]) for k in ("data_tx_kbps", "data_rx_kbps", "acked_kbps")) or
                    key in previous and row["time_us"] - previous[key] != row["dt_us"]):
                    raise ValueError(f"строка {line}: нарушен учёт времени или счётчиков пути")
                previous[key] = row["time_us"]
                yield row
                continue
            row = {key: value if key in ("case", "mask", "phase", "bbr_phase") else int(value) for key, value in raw.items()}
            key = (row["case"], row["mask"], row.get("trial"), row["side"], row["path"])
            valid = row["dt_us"] > 0 and row["unacked_bytes"] == row["send_bytes"] + row["wait_ack_bytes"]
            valid &= row["send_count"] == row["send_fresh"] + row["send_retries"]
            valid &= row["flight_min"] <= row["flight_bytes"] <= row["flight_max"]
            valid &= row["cwnd_min"] <= row["cwnd_bytes"] <= row["cwnd_max"]
            valid &= row["early_ordinary_ack_entries"] <= row["ack_only_entries"] <= row["ack_entries"]
            valid &= row["early_ordinary_ack_packets"] <= row["ordinary_ack_only_packets"] <= row["ack_only_packets"]
            valid &= row["retries"] <= row["data_packets"] and row["rtt_samples"] <= row["bbr_samples"]
            if "plain_bytes" in row:
                valid &= row["plain_bytes"] == sum(row[k] for k in ("data_tx_bytes", "ack_section_bytes", "rs_parity_bytes",
                                                                     "filler_bytes", "other_section_bytes"))
                valid &= row["retry_data_bytes"] <= row["data_tx_bytes"] and row["selector_chosen"] <= row["selector_eligible"]
                valid &= row["timed_first_sends"] <= row["data_packets"] - row["retries"]
                valid &= bool(row["channel_sent_packets"]) or not row["channel_queue_sum_us"]
            if key in previous:
                valid &= row["time_us"] - previous[key] == row["dt_us"]
            if not valid:
                raise ValueError(f"строка {line}: нарушен учёт очередей, счётчиков или времени")
            previous[key] = row["time_us"]
            yield row
        if not found:
            raise ValueError("CSV не содержит срезов")


def read_checks(path):
    """Численные критерии по номеру прогона. Ноль обозначает сравнение нескольких прогонов."""
    groups = {}
    with path.open(newline="", encoding="utf-8") as source:
        reader = csv.DictReader(source)
        if reader.fieldnames != "trial case mask time_us side path passed actual limit check".split():
            raise ValueError(f"{path.name}: неверный заголовок проверок")
        for line, row in enumerate(reader, 2):
            if None in row or None in row.values() or row["passed"] not in ("0", "1") or not row["check"]:
                raise ValueError(f"{path.name}:{line}: неполная запись проверки")
            values = [int(row[k]) for k in ("time_us", "side", "path", "passed", "actual", "limit")]
            groups.setdefault(int(row["trial"]), []).append([row["check"], *values])
    return groups


def read_events(path, trials):
    """Проверить привязку события и его числовые поля до построения таблицы."""
    groups = {}
    strings = {"case", "mask", "kind", "reason", "from", "to", "rx_pair", "entry_pair", "forward_rate_reason", "forward_rate_source"}
    with path.open(newline="", encoding="utf-8") as source:
        reader = csv.DictReader(source)
        keys = reader.fieldnames or []
        required = {"trial", "case", "mask", "time_us", "side", "path", "kind", "reason", "value", "threshold",
                    "acked_bytes", "data_to_ack_us", "rtt_us", "marks", "fresh_feedback"}
        if not required.issubset(keys) or len(keys) != len(set(keys)):
            raise ValueError(f"{path.name}: неверные поля событий")
        for line, raw in enumerate(reader, 2):
            if None in raw or None in raw.values():
                raise ValueError(f"{path.name}:{line}: неполное событие")
            row = {k: v if k in strings else int(v) for k, v in raw.items()}
            if (trials.get(row["trial"]) != (row["case"], row["mask"]) or row["side"] not in (0, 1)
                    or row["path"] < 0 or not int(row["mask"], 16) & (1 << row["path"])
                    or row["time_us"] < 0 or row["kind"] not in ("wait", "bootstrap", "bbr", "recovery", "passive-rtt") or not row["reason"]):
                raise ValueError(f"{path.name}:{line}: событие не соответствует прогону или пути")
            groups.setdefault(row["trial"], []).append(list(row.values()))
    return keys, groups


PAGE = r'''<!doctype html>
<html lang="ru"><meta charset="utf-8"><title>ETCP: очереди и pacing</title>
<style>
body{font:14px system-ui;margin:24px;background:#f5f7fa;color:#182438;max-width:1400px}
h1{font-size:23px}label{display:inline-block;margin:0 16px 12px 0}select,input{font:inherit;padding:4px}
canvas{display:block;width:100%;height:190px;background:white;border:1px solid #dae0e9;border-radius:6px}
section{margin:18px 0}h2{font-size:16px;margin:8px 0}small{color:#526176}.legend{margin:5px 0}
.legend span{margin-right:16px}table{border-collapse:collapse;background:white;width:100%}
td,th{text-align:left;padding:4px 12px;border-bottom:1px solid #e6eaf0}#raw{columns:2;column-gap:30px}
#raw table{break-inside:avoid}#status{font-weight:600;margin:8px 0}button{font:inherit;padding:5px 12px}
details{margin:12px 0}summary{cursor:pointer;font-weight:600}details table{margin-top:8px;font-variant-numeric:tabular-nums}
.failed{color:#8c241a;background:#fff0eb}
</style>
<h1>ETCP: динамика очередей, DATA и ACK</h1>
<p>Источник: <b id="source"></b>. <span id="summary"></span> Наведите курсор на график для просмотра всех полей среза.</p>
<label><span id="fixtureLabel">Стенд</span> <select id="fixture"></select></label><label id="sideLabel">Направление <select id="side"></select></label>
<label>Канал <select id="path"></select></label><label>Фаза <select id="phase"></select></label>
<label>От, с <input id="from" type="number" step="0.1" size="6"></label>
<label>До, с <input id="to" type="number" step="0.1" size="6"></label><button id="reset">Весь интервал</button>
<p><small>Очередь и бюджет допуска общие для соединения. Inflight, cwnd, pacing и подтверждённые байты относятся к выбранному пути.
Блокировки считаются в проверках выбора пути. Оранжевый фон обозначает BBR PROBE_RTT.
<span id="emulatorNote">Пики очереди и задержки эмулятора накоплены с последнего сброса его статистики.</span></small></p>
<details id="trialChecks" hidden><summary></summary><table></table></details>
<details id="suiteChecks" hidden><summary></summary><table></table></details>
<details id="eventPanel" hidden><summary></summary>
<label>Причина <select id="eventFilter"></select></label><button id="prevEvents">Назад</button> <button id="nextEvents">Дальше</button>
<small id="eventCount"></small><div style="overflow:auto"><table id="eventTable"></table></div></details>
<div id="status"></div><div id="charts"></div><h2>Исходный срез</h2><div id="raw"></div>
<script>
const groups=__ROWS__, keys=__KEYS__, checks=__CHECKS__, eventGroups=__EVENTS__, eventKeys=__EVENT_KEYS__, sourceName=__SOURCE__;
const $=id=>document.getElementById(id), colors=['#1768ac','#dc4e41','#2b8c59','#8856a7','#d08800','#444'];
const rate=(r,k)=>r[k]*8000/r.dt_us, kb=r=>r/1024;
const live=keys.includes('connection');
const phases=['none','BOOTSTRAP','STARTUP','DRAIN','PROBE_RTT','DOWN','CRUISE','CRUISE_PROBE','REFILL','UP'];
const definitions=live?[
 ['Окно и очередь, КиБ',[['В полёте',r=>kb(r.flight_bytes)],['Допуск DATA',r=>kb(r.cwnd_bytes)],['Окно модели',r=>kb(r.model_cwnd_bytes)],
  ['Очередь соединения',r=>kb(r.queued_bytes)]]],
 ['Скорость, кбит/с',[['DATA TX',r=>r.data_tx_kbps],['DATA RX локально',r=>r.data_rx_kbps],['Подтверждено пиром',r=>r.acked_kbps],
  ['Темп шейпера',r=>r.pacing_Bps*8/1000]]],
 ['Фаза BBR',[['Фаза на конец интервала',r=>phases.indexOf(r.phase)]]],
 ['Потери и повторы, попыток за срез',[['Потеря по RTO',r=>r.loss_rto],['Потеря по GAP',r=>r.loss_gap],
  ['Восстановлено RS у пира',r=>r.loss_rs],['Отправлено повторно',r=>r.retries]]],
 ['Задержка, мс',[['SRTT',r=>r.srtt_us/1000],['min RTT',r=>r.min_rtt_us/1000],['Базовый RTO',r=>r.rto_us/1000]]],
 ['Ограничения отправки',[['Отказы выбора по окну, раз',r=>r.window_blocks],['Таймер pacing активен, 0/1',r=>r.pacer_wait],
  ['Драйвер не готов, 0/1',r=>1-r.io_ready]]],
 ['Трафик транспорта, кбит/с',[['TX с заголовками ETCP',r=>rate(r,'wire_tx_bytes')],['RX с заголовками ETCP',r=>rate(r,'wire_rx_bytes')]]]
]:[
 ['Очереди: пакеты',[['Приложение',r=>r.app_count],['Фрагменты',r=>r.fragment_count],['send',r=>r.send_count],
  ['wait_ack',r=>r.wait_ack_count],['ACK',r=>r.ack_count]]],
 ['Окно канала: КиБ',[['inflight',r=>kb(r.flight_bytes)],['cwnd',r=>kb(r.cwnd_bytes)],
  ['min flight',r=>kb(r.flight_min)],['max flight',r=>kb(r.flight_max)]]],
 ['Скорость: кбит/с',[['Темп линии',r=>r.pacing_Bps*8/1000],['DATA TX',r=>rate(r,'data_tx_bytes')],
  ['новые DATA RX',r=>rate(r,'fresh_rx_bytes')],['Линия Ethernet в эмуляторе',r=>rate(r,'wire_sent_bytes')]]],
 ['Pacer: долг и срок готовности, мкс',[['Долг (+) / кредит (−)',r=>r.pacer_debt_us],
  ['До готовности',r=>r.pacer_ready_us],['min debt',r=>r.debt_min_us],['max debt',r=>r.debt_max_us],['Допуск 1мс',r=>1000]]],
 ['ACK: накладные расходы, кбит/с',[['Отдельные ACK на линии',r=>rate(r,'ack_only_wire_bytes')],
  ['ACK внутри DATA',r=>rate(r,'ack_piggy_bytes')]]],
 ['Задержка ACK и RTT: мс',[['ACK-only mean',r=>r.ack_only_entries?r.ack_only_delay_sum_us/r.ack_only_entries/1000:0],
  ['ACK max',r=>r.ack_delay_max_us/1000],['SRTT',r=>r.srtt_us/1000],['min RTT',r=>r.min_rtt_us===4294967295?0:r.min_rtt_us/1000]]],
 ['Наблюдения блокировки выбора: проверки за срез',[['Окно',r=>r.selection_window_blocked],
  ['Pacer',r=>r.selection_pacer_blocked],['ACK-пакеты раньше дедлайна',r=>r.early_ordinary_ack_packets]]],
 ['Потери и повторы, пакетов за срез',[['Потерял эмулятор',r=>r.channel_lost],['Отбросила очередь эмулятора',r=>r.channel_dropped],
  ['Отправлено повторно',r=>r.retries]]],
 ['Эмулятор: ожидающие пакеты',[['Все ожидающие (delay + сериализация + HOLD)',r=>r.channel_pending]]]
];
if(live||keys.includes('bbr_phase')){
 definitions.splice(1,0,['Допуск соединения, КиБ',[['Бюджет',r=>kb(live?r.budget_bytes:r.admission_budget)],
  ['Занято DATA',r=>kb(r.unacked_bytes)],['Ждёт отправки',r=>kb(live?r.queued_bytes:r.app_bytes+r.fragment_bytes+r.send_bytes+r.normalizer_bytes+r.pending_bytes)]]]);
 if(!live)definitions.splice(3,0,['Фаза BBR',[['Фаза на конец интервала',r=>phases.indexOf(r.bbr_phase)]]],
  ['Физические попытки за интервал',[['Потеря по RTO',r=>r.loss_rto],['Потеря по GAP',r=>r.loss_gap],
   ['Восстановлено RS у пира',r=>r.loss_rs],['Отправлено повторно',r=>r.retries]]],
  ['Скорость DATA, кбит/с',[['TX',r=>rate(r,'data_tx_bytes')],['RX на линии',r=>rate(r,'data_rx_bytes')],['Подтверждено пиром',r=>rate(r,'acked_bytes')]]]);
}
if(keys.includes('selector_eligible')){
 const blocked=(r,fixtureKey,liveKey)=>live?r[liveKey]:r[fixtureKey];
 definitions.push(['Выбор пути, проверок за срез',[['Окно',r=>blocked(r,'selector_window','window_blocks')],
  ['Pacing',r=>blocked(r,'selector_pacing','pacing_blocks')],['I/O',r=>blocked(r,'selector_io','io_blocks')],
  ['Подходит',r=>r.selector_eligible],['Выбран',r=>r.selector_chosen]]],
  ['Прямая задержка входящего направления на этой стороне, мс',[['Опорный RTT',r=>r.rx_ref_us/1000],
   ['Добавочная задержка',r=>r.rx_extra_us/1000],['Шум',r=>r.rx_jitter_us/1000]]]);
}
if(keys.includes('plain_bytes')){
 const mean=(sum,n)=>n?sum/n/1000:NaN;
 const byPhase={'steady':'application goodput >=85% capacity (kbps)','periodic':'periodic goodput >=85% offered rate (kbps)',
  'bulk':'bulk goodput in second 500ms >=85% capacity (kbps)','wifi-clean-recovery':'WIFI clean recovery goodput >=85% capacity'};
 const threshold=r=>checks[r.trial]?.find(c=>c[0]===byPhase[r.phase]&&(c[2]===r.side||(c[2]===-1&&r.side===0)))?.[6]??NaN;
 definitions.push(['Полезная скорость приложения по всем путям направления, кбит/с',[['Принято приложением',r=>rate(r,'app_delta_bytes')],['Порог средней скорости за фазу',threshold]]],
  ['Ожидание первой отправки, среднее по отправленным фрагментам, мс',[['До допуска',r=>mean(r.admission_sum_us,r.timed_first_sends)],
   ['После допуска',r=>mean(r.ready_sum_us,r.timed_first_sends)]]],
  ['Время в эмуляторе сверх заданной задержки, мс',[['На вышедшую датаграмму',r=>mean(r.channel_queue_sum_us,r.channel_sent_packets)]]],
  ['Состав исходящих датаграмм ETCP, кбит/с',[['Новые DATA',r=>rate(r,'data_tx_bytes')-rate(r,'retry_data_bytes')],
   ['Повторы DATA',r=>rate(r,'retry_data_bytes')],['Обратная связь',r=>rate(r,'ack_section_bytes')],
   ['RS-паритет',r=>rate(r,'rs_parity_bytes')],['Заполнитель',r=>rate(r,'filler_bytes')],['Прочие поля и заголовки секций',r=>rate(r,'other_section_bytes')]]]);
}
if(keys.includes('rx_clear_us')){
 definitions.push(['Порог очереди и осушения на локальном приёмнике, мс',[['Превышение',r=>r.rx_extra_us/1000],
  ['Порог очереди',r=>r.rx_threshold_us/1000],['Порог осушения',r=>r.rx_clear_us/1000],['Допуск дрейфа',r=>r.rx_drift_us/1000]]],
  ['Обработка на локальном приёмнике, мс',[['От метки приёма до обработки ETCP',r=>r.rx_dispatch_packets?r.rx_dispatch_sum_us/r.rx_dispatch_packets/1000:NaN]]]);
}
let eventPage=0, trialEvents=[], visibleEvents=[];
function refreshEvents(){
 const panel=$('eventPanel'), lo=Number($('from').value)*1e6, hi=Number($('to').value)*1e6;
 const phase=$('phase').value;
 const periods=[];
 for(const r of filtered()){
  const start=r.time_us-r.dt_us, end=periods.at(-1);
  if(end && start===end[1])end[1]=r.time_us;else periods.push([start,r.time_us]);
 }
 const selected=trialEvents.filter(e=>e.side===Number($('side').value)&&String(e.path)===$('path').value&&e.time_us>=lo&&e.time_us<=hi&&
  (phase==='*'||periods.some(([a,b])=>e.time_us>=a&&e.time_us<=b)));
 panel.hidden=!selected.length;if(panel.hidden)return;
 options('eventFilter',[['*','Все'],...[...new Set(selected.map(e=>e.reason))].sort().map(v=>[v,v])]);
 visibleEvents=selected.filter(e=>$('eventFilter').value==='*'||e.reason===$('eventFilter').value);
 panel.querySelector('summary').textContent='Решения BBR в выбранном интервале · '+selected.length;
 eventPage=0;showEvents();
}
function forwardMarks(mask){
 return ['VALID','QUEUE','LOSS','DRAINED','NOISY'].filter((_,bit)=>mask&(1<<bit)).join('+')||'—';
}
function waitValues(e){
 if(e.reason==='feedback-flags'||e.reason==='need-drained-report')return forwardMarks(e.value)+' / '+forwardMarks(e.threshold);
 return e.kind==='wait'||e.threshold?e.value+' / '+e.threshold:'—';
}
function showEvents(){
 const begin=eventPage*50, rows=visibleEvents.slice(begin,begin+50), table=$('eventTable');table.replaceChildren();
 const columns=[['t, с',e=>(e.time_us/1e6).toFixed(4)],['Решение',e=>e.kind+' / '+e.reason],
  ['Фаза',e=>e.from&&e.from!==e.to?e.from+' → '+e.to:e.to],['Окно, Б',e=>e.cwnd_before+' → '+e.cwnd_after],
  ['Факт / порог',waitValues],['RX, Б/с',e=>e.forward_Bps||'—'],['Подтверждено, Б',e=>e.acked_bytes||'—'],
  ['DATA → ACK, мс',e=>e.data_to_ack_us?e.data_to_ack_us/1000:'—'],['RTT, мс',e=>e.rtt_us?e.rtt_us/1000:'—'],
  ['Метки',e=>forwardMarks(e.marks)],['Задержка / шум, мс',e=>e.fresh_feedback?e.delay_us/1000+' / '+e.jitter_us/1000:'—'],
  ['Пара RX / ACK',e=>[e.rx_pair,e.entry_pair].filter(Boolean).join(' / ')],['ΔTX / ΔRX пары RX, мкс',e=>e.rx_tx_gap_us+' / '+e.rx_rx_gap_us],
  ['Источник скорости RX',e=>e.forward_rate_source||''],['Причина отсутствия скорости RX',e=>e.forward_rate_reason||'']];
 const head=table.createTHead().insertRow();for(const [title] of columns){const th=document.createElement('th');th.textContent=title;head.append(th);}
 const body=table.createTBody();for(const e of rows){const tr=body.insertRow();for(const [,v] of columns)tr.insertCell().textContent=v(e);}
 $('eventCount').textContent=(begin+1)+'–'+(begin+rows.length)+' из '+visibleEvents.length;
 $('prevEvents').disabled=begin===0;$('nextEvents').disabled=begin+rows.length>=visibleEvents.length;
}
$('eventFilter').onchange=refreshEvents;$('prevEvents').onclick=()=>{eventPage--;showEvents();};$('nextEvents').onclick=()=>{eventPage++;showEvents();};
let current=[], selectedTime=null;
function options(id,values){
 const select=$(id),old=select.value;select.replaceChildren();
 for(const [value,label] of values){const o=document.createElement('option');o.value=value;o.textContent=label;select.append(o);}
 if(values.some(v=>String(v[0])===old))select.value=old;
}
const pathKey=r=>live?r.path+' / '+r.generation+' / '+r.epoch:String(r.path);
let groupRows=[];
function showChecks(id,label,rows){
 const panel=$(id);panel.hidden=!rows?.length;if(panel.hidden)return;
 const table=panel.querySelector('table');table.replaceChildren();const header=table.createTHead().insertRow();
 for(const name of ['Критерий','Время, с','Направление','Путь','Факт','Порог','Результат']){
  const th=document.createElement('th');th.textContent=name;header.append(th);
 }
 const body=table.createTBody();let passed=0;
 for(const [check,time,side,path,ok,actual,limit] of rows){
  const tr=body.insertRow();if(ok)passed++;else tr.className='failed';
  for(const value of [check,time?(time/1e6).toFixed(3):'—',side===-1?'—':side?'B → A':'A → B',path===-1?'—':path,actual,limit,ok?'PASS':'FAIL']){
   tr.insertCell().textContent=value;
  }
 }
 panel.querySelector('summary').textContent=label+' · пройдено '+passed+' из '+rows.length;
}
async function loadGroup(){
 const name=$('fixture').value;groupRows=[];$('charts').replaceChildren();$('raw').replaceChildren();$('status').textContent='Чтение срезов…';
 $('trialChecks').hidden=true;$('eventPanel').hidden=true;
 try{let values=groups[name];
  if(typeof values==='string'){
   const bytes=Uint8Array.from(atob(values),s=>s.charCodeAt(0));
   const stream=new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));values=await new Response(stream).json();
  }
  if($('fixture').value!==name)return;
  groupRows=values.map(v=>{const row={};keys.forEach((key,i)=>row[key]=v[i]);return row;});
  trialEvents=(eventGroups[groupRows[0].trial]||[]).map(v=>Object.fromEntries(eventKeys.map((k,i)=>[k,v[i]])));
  showChecks('trialChecks','Критерии прогона',checks[groupRows[0].trial]);updateChoices();
 }catch(error){if($('fixture').value===name)$('status').textContent='Ошибка чтения срезов: '+error.message;}
}
function updateChoices(){
 const fixture=groupRows;if(!live)options('side',[...new Set(fixture.map(r=>r.side))].sort().map(v=>[v,v?'B → A':'A → B']));
 const side=fixture.filter(r=>live||r.side===Number($('side').value));
 options('path',[...new Set(side.map(pathKey))].sort().map(v=>[v,v]));
 options('phase',[['*','Все'],...[...new Set(side.map(r=>r.phase))].map(v=>[v,v])]);
 updateRange();
}
function filtered(){return groupRows.filter(r=>(live||r.side===Number($('side').value))&&pathKey(r)===$('path').value&&
 ($('phase').value==='*'||r.phase===$('phase').value));}
function updateRange(){
 const v=filtered();$('from').value=v.length?(v[0].time_us-v[0].dt_us)/1e6:0;$('to').value=v.length?v.at(-1).time_us/1e6:1;draw();
}
function showRaw(row){
 if(!row)return;$('status').textContent=`t=${(row.time_us/1e6).toFixed(6)} с; dt=${row.dt_us} мкс; `+
  (live?`BBR ${row.phase}${row.event?' · '+row.event:''}. Событий за срез: ${row.event_count}`:`${row.phase}; BBR ${row.bbr_phase||row.bbr_mode+'/'+row.bbr_cycle}`);
 const table=document.createElement('table');
 for(const [key,value] of Object.entries(row)){const tr=table.insertRow();tr.insertCell().textContent=key;tr.insertCell().textContent=value;}
 $('raw').replaceChildren(table);
}
function draw(){
 const lo=Number($('from').value)*1e6,hi=Number($('to').value)*1e6;
 current=filtered().filter(r=>r.time_us>=lo&&r.time_us<=hi);$('charts').replaceChildren();refreshEvents();
 if(!current.length){$('status').textContent='В выбранном диапазоне нет срезов';$('raw').replaceChildren();return;}
 const first=current[0].time_us,last=Math.max(first+1,current.at(-1).time_us);
 for(const [title,series] of definitions){
  const section=document.createElement('section'),heading=document.createElement('h2');heading.textContent=title;section.append(heading);
  const legend=document.createElement('div');legend.className='legend';
  series.forEach(([label],i)=>{const span=document.createElement('span');span.style.color=colors[i];span.textContent='● '+label;legend.append(span);});
  section.append(legend);const canvas=document.createElement('canvas');section.append(canvas);$('charts').append(section);
  const ratio=window.devicePixelRatio||1,w=canvas.clientWidth,h=190;canvas.width=w*ratio;canvas.height=h*ratio;
  const c=canvas.getContext('2d');c.scale(ratio,ratio);const left=65,right=w-18,top=12,bottom=h-26;
  const phaseChart=title==='Фаза BBR';
  let ymin=0,ymax=1;for(const r of current)for(const [,value]of series){const v=value(r);if(!Number.isFinite(v))continue;ymin=Math.min(ymin,v);ymax=Math.max(ymax,v);}
  if(phaseChart)ymax=phases.length-1;
  if(ymax===ymin)ymax=ymin+1;const x=t=>left+(t-first)/(last-first)*(right-left),y=v=>bottom-(v-ymin)/(ymax-ymin)*(bottom-top);
  for(let i=0;i<current.length;i++)if(current[i].bbr_mode===3||(live&&current[i].phase==='PROBE_RTT')){
   c.fillStyle='#fff0d4';c.fillRect(x(current[i].time_us),top,Math.max(1,x(current[i+1]?.time_us||last)-x(current[i].time_us)),bottom-top);
  }
  c.font='11px system-ui';c.fillStyle='#526176';c.strokeStyle='#e3e8ef';
  for(let n=0,nmax=phaseChart?phases.length-1:4;n<=nmax;n++){const value=ymin+(ymax-ymin)*n/nmax,yy=y(value);c.beginPath();c.moveTo(left,yy);c.lineTo(right,yy);c.stroke();
   c.fillText(phaseChart?phases[n]:value.toFixed(Math.abs(value)<10?2:0),3,yy+4,left-5);
   if(!phaseChart||n%3===0){const t=first+(last-first)*n/nmax;c.fillText((t/1e6).toFixed(2),x(t)-12,h-6);}}
  series.forEach(([,value],i)=>{c.strokeStyle=colors[i];c.lineWidth=i<2?1.8:1;c.beginPath();let previous=null;
   current.forEach(r=>{const v=value(r);if(!Number.isFinite(v)){previous=null;return;}
    const xx=x(r.time_us),yy=y(v);if(!previous||r.time_us-previous.time_us!==r.dt_us)c.moveTo(xx,yy);
    else {if(phaseChart)c.lineTo(xx,y(value(previous)));c.lineTo(xx,yy);}previous=r;});c.stroke();});
  canvas.onmousemove=event=>{const t=first+(event.offsetX-left)/(right-left)*(last-first);
   const row=current.reduce((a,b)=>Math.abs(a.time_us-t)<Math.abs(b.time_us-t)?a:b);selectedTime=row.time_us;showRaw(row);};
 }
 showRaw(current.reduce((a,b)=>Math.abs(a.time_us-(selectedTime??first))<Math.abs(b.time_us-(selectedTime??first))?a:b));
}
$('source').textContent=sourceName;
showChecks('suiteChecks','Сравнение прогонов',checks[0]);
if(live){$('fixtureLabel').textContent='Пир / соединение';$('sideLabel').style.display='none';$('emulatorNote').hidden=true;}
const names=Object.keys(groups);
if(keys.includes('trial_failures'))$('summary').textContent=`Прогонов ${names.length}. С ошибками ${names.filter(n=>n.includes(' · FAIL (')).length}.`;
options('fixture',names.map(v=>[v,v]));
$('fixture').onchange=loadGroup;$('side').onchange=updateChoices;$('path').onchange=updateRange;$('phase').onchange=updateRange;
$('from').onchange=draw;$('to').onchange=draw;$('reset').onclick=updateRange;window.onresize=draw;loadGroup();
</script></html>'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument("html", type=Path)
    args = parser.parse_args()
    try:
        groups, keys, count = {}, [], 0
        trials = {}
        for row in read_samples(args.csv):
            if not keys:
                keys = list(row)
            if "peer" in row:
                group = f"{row['peer']} / {row['connection']}"
            else:
                group = f"{row['case']} · mask {row['mask']}"
                if "trial" in row:
                    trials[row["trial"]] = (row["case"], row["mask"])
                    result = f"FAIL ({row['trial_failures']})" if row['trial_failures'] else "PASS"
                    group += f" · #{row['trial']} · {result}"
            groups.setdefault(group, []).append(list(row.values()))
            count += 1
        def encode(data):
            return json.dumps(data, ensure_ascii=False, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
        # Большие прогоны распаковываются в браузере по выбору, один за раз.
        for group, values in groups.items():
            if len(values) > 1000:
                groups[group] = base64.b64encode(gzip.compress(encode(values).encode(), compresslevel=3, mtime=0)).decode("ascii")
        checks_path = args.csv.with_name(args.csv.name + ".checks.csv")
        checks = read_checks(checks_path) if "trial" in keys and checks_path.exists() else {}
        events_path = args.csv.with_name(args.csv.name + ".events.csv")
        event_keys, events = read_events(events_path, trials) if trials and events_path.exists() else ([], {})
        page = PAGE.replace("__KEYS__", encode(keys)).replace("__CHECKS__", encode(checks)).replace("__SOURCE__", encode(args.csv.name))
        page = page.replace("__EVENT_KEYS__", encode(event_keys)).replace("__EVENTS__", encode(events)).replace("__ROWS__", encode(groups), 1)
        args.html.write_text(page, encoding="utf-8")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"Ошибка отчёта ETCP: {error}\n")
    print(f"Проверено {count} срезов, групп {len(groups)}; отчёт: {args.html}")


if __name__ == "__main__":
    main()
