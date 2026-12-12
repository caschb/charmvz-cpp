#include "builders.h"
#include "schema.h"
#include <algorithm>
#include <limits>
#include <spdlog/spdlog.h>

namespace charmvz::builders {

ExecutionBuilder::ExecutionBuilder(ParquetWriter &writer,
                                   std::shared_ptr<arrow::Schema> schema,
                                   int32_t total_papi_events)
    : writer_(writer), schema_(std::move(schema)),
      total_papi_events_(std::clamp(total_papi_events, 0,
                                    static_cast<int32_t>(NUMPAPIEVENTS))) {
  ReserveBatch();
}

void ExecutionBuilder::ReserveBatch() {
  for (arrow::ArrayBuilder *builder : std::initializer_list<arrow::ArrayBuilder *>{
           &pe_id, &event, &instance_id, &ep_id, &src_pe, &msg_idx, &msg_len,
           &start_time_us, &recv_time_us, &start_cpu_us, &end_time_us,
           &end_cpu_us, &wall_duration_us, &cpu_duration_us, &queue_wait_us}) {
    PARQUET_THROW_NOT_OK(builder->Reserve(ROW_GROUP_SIZE));
  }
  for (int32_t i = 0; i < total_papi_events_; ++i) {
    PARQUET_THROW_NOT_OK(papi_begin_[i].Reserve(ROW_GROUP_SIZE));
    PARQUET_THROW_NOT_OK(papi_end_[i].Reserve(ROW_GROUP_SIZE));
    PARQUET_THROW_NOT_OK(papi_delta_[i].Reserve(ROW_GROUP_SIZE));
  }
}

void ExecutionBuilder::Append(const LogEntry &begin, const LogEntry *end,
                              int32_t execution_pe_id, int64_t inst_id) {
  pe_id.UnsafeAppend(execution_pe_id);
  event.UnsafeAppend(begin.event);
  if (inst_id >= 0) {
    instance_id.UnsafeAppend(inst_id);
  } else {
    instance_id.UnsafeAppendNull();
  }
  ep_id.UnsafeAppend(begin.eIdx);
  src_pe.UnsafeAppend(begin.pe);
  msg_idx.UnsafeAppend(begin.mIdx);
  msg_len.UnsafeAppend(begin.msglen);

  start_time_us.UnsafeAppend(static_cast<int64_t>(begin.itime));
  // The runtime writes -1 (as the unsigned maximum) when it has no receive
  // time. Any other value, including 0, is stored as written.
  const bool has_recv = begin.irecvtime != std::numeric_limits<uint64_t>::max();
  if (has_recv) {
    recv_time_us.UnsafeAppend(static_cast<int64_t>(begin.irecvtime));
    queue_wait_us.UnsafeAppend(static_cast<int64_t>(begin.itime) -
                               static_cast<int64_t>(begin.irecvtime));
  } else {
    recv_time_us.UnsafeAppendNull();
    queue_wait_us.UnsafeAppendNull();
  }
  start_cpu_us.UnsafeAppend(begin.icputime);

  if (end != nullptr) {
    end_time_us.UnsafeAppend(static_cast<int64_t>(end->itime));
    end_cpu_us.UnsafeAppend(end->icputime);
    wall_duration_us.UnsafeAppend(static_cast<int64_t>(end->itime) -
                                  static_cast<int64_t>(begin.itime));
    cpu_duration_us.UnsafeAppend(static_cast<int64_t>(end->icputime) -
                                 static_cast<int64_t>(begin.icputime));
  } else {
    end_time_us.UnsafeAppendNull();
    end_cpu_us.UnsafeAppendNull();
    wall_duration_us.UnsafeAppendNull();
    cpu_duration_us.UnsafeAppendNull();
  }

  for (int32_t i = 0; i < total_papi_events_; ++i) {
    const int64_t begin_value = static_cast<int64_t>(begin.papiValues[i]);
    papi_begin_[i].UnsafeAppend(begin_value);
    if (end != nullptr) {
      const int64_t end_value = static_cast<int64_t>(end->papiValues[i]);
      papi_end_[i].UnsafeAppend(end_value);
      papi_delta_[i].UnsafeAppend(end_value - begin_value);
    } else {
      papi_end_[i].UnsafeAppendNull();
      papi_delta_[i].UnsafeAppendNull();
    }
  }

  TryFlush();
}

void ExecutionBuilder::Flush() {
  if (pe_id.length() == 0)
    return;
  const int64_t rows = pe_id.length();
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  arrays.reserve(schema_->num_fields());
  auto finish = [&](arrow::ArrayBuilder &builder) {
    std::shared_ptr<arrow::Array> array;
    PARQUET_THROW_NOT_OK(builder.Finish(&array));
    arrays.push_back(std::move(array));
  };
  std::shared_ptr<arrow::Array> absent;
  auto finish_papi = [&](std::array<arrow::Int64Builder, NUMPAPIEVENTS> &set) {
    for (int32_t i = 0; i < static_cast<int32_t>(NUMPAPIEVENTS); ++i) {
      if (i < total_papi_events_) {
        finish(set[i]);
        continue;
      }
      if (!absent) {
        absent = arrow::MakeArrayOfNull(arrow::int64(), rows).ValueOrDie();
      }
      arrays.push_back(absent);
    }
  };

  // Column order of schema::execution().
  for (arrow::ArrayBuilder *builder : std::initializer_list<arrow::ArrayBuilder *>{
           &pe_id, &event, &instance_id, &ep_id, &src_pe, &msg_idx, &msg_len,
           &start_time_us, &recv_time_us, &start_cpu_us, &end_time_us,
           &end_cpu_us}) {
    finish(*builder);
  }
  finish_papi(papi_begin_);
  finish_papi(papi_end_);
  finish(wall_duration_us);
  finish(cpu_duration_us);
  finish(queue_wait_us);
  finish_papi(papi_delta_);

  auto batch = arrow::RecordBatch::Make(schema_, rows, arrays);
  writer_.WriteBatch(batch);
  ReserveBatch();
}

IdleIntervalBuilder::IdleIntervalBuilder(ParquetWriter &writer)
    : writer_(writer), schema_(charmvz::schema::idle_interval()) {}

void IdleIntervalBuilder::Append(int32_t idle_pe_id, const LogEntry &begin,
                                 const LogEntry *end) {
  PARQUET_THROW_NOT_OK(pe_id.Append(idle_pe_id));
  const int64_t start = static_cast<int64_t>(begin.itime);
  PARQUET_THROW_NOT_OK(start_time_us.Append(start));
  if (end != nullptr) {
    const int64_t end_value = static_cast<int64_t>(end->itime);
    PARQUET_THROW_NOT_OK(end_time_us.Append(end_value));
    PARQUET_THROW_NOT_OK(duration_us.Append(end_value - start));
  } else {
    PARQUET_THROW_NOT_OK(end_time_us.AppendNull());
    PARQUET_THROW_NOT_OK(duration_us.AppendNull());
  }
  TryFlush();
}

void IdleIntervalBuilder::Flush() {
  if (pe_id.length() == 0)
    return;
  std::shared_ptr<arrow::Array> arr_pe_id, arr_start, arr_end, arr_dur;
  PARQUET_THROW_NOT_OK(pe_id.Finish(&arr_pe_id));
  PARQUET_THROW_NOT_OK(start_time_us.Finish(&arr_start));
  PARQUET_THROW_NOT_OK(end_time_us.Finish(&arr_end));
  PARQUET_THROW_NOT_OK(duration_us.Finish(&arr_dur));

  auto batch = arrow::RecordBatch::Make(
      schema_, arr_pe_id->length(), {arr_pe_id, arr_start, arr_end, arr_dur});
  writer_.WriteBatch(batch);
}

ChareInstanceBuilder::ChareInstanceBuilder(ParquetWriter &writer)
    : writer_(writer), schema_(charmvz::schema::chare_instance()) {}

void ChareInstanceBuilder::Append(const ChareInstanceRecord &instance) {
  PARQUET_THROW_NOT_OK(instance_id.Append(instance.instance_id));
  PARQUET_THROW_NOT_OK(collection_id.Append(instance.collection_id));
  PARQUET_THROW_NOT_OK(index_0.Append(instance.index_0));
  PARQUET_THROW_NOT_OK(index_1.Append(instance.index_1));
  PARQUET_THROW_NOT_OK(index_2.Append(instance.index_2));
  PARQUET_THROW_NOT_OK(index_3.Append(instance.index_3));
  PARQUET_THROW_NOT_OK(index_4.Append(instance.index_4));
  PARQUET_THROW_NOT_OK(index_5.Append(instance.index_5));
  TryFlush();
}

void ChareInstanceBuilder::Flush() {
  if (instance_id.length() == 0)
    return;
  std::shared_ptr<arrow::Array> arr_id, arr_cid, arr_i0, arr_i1, arr_i2, arr_i3,
      arr_i4, arr_i5;
  PARQUET_THROW_NOT_OK(instance_id.Finish(&arr_id));
  PARQUET_THROW_NOT_OK(collection_id.Finish(&arr_cid));
  PARQUET_THROW_NOT_OK(index_0.Finish(&arr_i0));
  PARQUET_THROW_NOT_OK(index_1.Finish(&arr_i1));
  PARQUET_THROW_NOT_OK(index_2.Finish(&arr_i2));
  PARQUET_THROW_NOT_OK(index_3.Finish(&arr_i3));
  PARQUET_THROW_NOT_OK(index_4.Finish(&arr_i4));
  PARQUET_THROW_NOT_OK(index_5.Finish(&arr_i5));

  auto batch = arrow::RecordBatch::Make(
      schema_, arr_id->length(),
      {arr_id, arr_cid, arr_i0, arr_i1, arr_i2, arr_i3, arr_i4, arr_i5});
  writer_.WriteBatch(batch);
}

UserEventBuilder::UserEventBuilder(ParquetWriter &writer)
    : writer_(writer), schema_(charmvz::schema::user_event()) {}

void UserEventBuilder::Append(const UserEventOccurrence &occurrence) {
  PARQUET_THROW_NOT_OK(pe_id.Append(occurrence.pe_id));
  PARQUET_THROW_NOT_OK(record_type.Append(occurrence.record_type));

  auto append_optional_int32 = [](arrow::Int32Builder &builder, bool present,
                                  int32_t value) {
    if (present) {
      PARQUET_THROW_NOT_OK(builder.Append(value));
    } else {
      PARQUET_THROW_NOT_OK(builder.AppendNull());
    }
  };

  append_optional_int32(user_event_id, occurrence.has_user_event_id,
                        occurrence.user_event_id);
  if (occurrence.has_name) {
    PARQUET_THROW_NOT_OK(name.Append(occurrence.name));
  } else {
    PARQUET_THROW_NOT_OK(name.AppendNull());
  }
  append_optional_int32(event, occurrence.has_event, occurrence.event);
  append_optional_int32(nested_id, occurrence.has_nested_id,
                        occurrence.nested_id);

  PARQUET_THROW_NOT_OK(start_time_us.Append(occurrence.start_time_us));
  if (occurrence.has_end_time) {
    PARQUET_THROW_NOT_OK(end_time_us.Append(occurrence.end_time_us));
    PARQUET_THROW_NOT_OK(
        duration_us.Append(occurrence.end_time_us - occurrence.start_time_us));
  } else {
    PARQUET_THROW_NOT_OK(end_time_us.AppendNull());
    PARQUET_THROW_NOT_OK(duration_us.AppendNull());
  }

  append_optional_int32(user_supplied_int, occurrence.has_user_supplied_int,
                        occurrence.user_supplied_int);
  if (occurrence.has_note) {
    PARQUET_THROW_NOT_OK(note.Append(occurrence.note));
  } else {
    PARQUET_THROW_NOT_OK(note.AppendNull());
  }

  TryFlush();
}

void UserEventBuilder::Flush() {
  if (pe_id.length() == 0)
    return;
  std::vector<std::shared_ptr<arrow::Array>> arrays(11);
  PARQUET_THROW_NOT_OK(pe_id.Finish(&arrays[0]));
  PARQUET_THROW_NOT_OK(record_type.Finish(&arrays[1]));
  PARQUET_THROW_NOT_OK(user_event_id.Finish(&arrays[2]));
  PARQUET_THROW_NOT_OK(name.Finish(&arrays[3]));
  PARQUET_THROW_NOT_OK(event.Finish(&arrays[4]));
  PARQUET_THROW_NOT_OK(nested_id.Finish(&arrays[5]));
  PARQUET_THROW_NOT_OK(start_time_us.Finish(&arrays[6]));
  PARQUET_THROW_NOT_OK(end_time_us.Finish(&arrays[7]));
  PARQUET_THROW_NOT_OK(duration_us.Finish(&arrays[8]));
  PARQUET_THROW_NOT_OK(user_supplied_int.Finish(&arrays[9]));
  PARQUET_THROW_NOT_OK(note.Finish(&arrays[10]));

  auto batch = arrow::RecordBatch::Make(schema_, arrays[0]->length(), arrays);
  writer_.WriteBatch(batch);
}

UserStatBuilder::UserStatBuilder(ParquetWriter &writer)
    : writer_(writer), schema_(charmvz::schema::user_stat()) {}

void UserStatBuilder::Append(const UserStatSample &sample) {
  PARQUET_THROW_NOT_OK(pe_id.Append(sample.pe_id));
  PARQUET_THROW_NOT_OK(stat_id.Append(sample.stat_id));
  if (sample.has_name) {
    PARQUET_THROW_NOT_OK(name.Append(sample.name));
  } else {
    PARQUET_THROW_NOT_OK(name.AppendNull());
  }
  PARQUET_THROW_NOT_OK(time_us.Append(sample.time_us));
  PARQUET_THROW_NOT_OK(stat_value.Append(sample.stat_value));
  if (sample.has_user_time) {
    PARQUET_THROW_NOT_OK(user_time_s.Append(sample.user_time_s));
  } else {
    PARQUET_THROW_NOT_OK(user_time_s.AppendNull());
  }
  TryFlush();
}

void UserStatBuilder::Flush() {
  if (pe_id.length() == 0)
    return;
  std::vector<std::shared_ptr<arrow::Array>> arrays(6);
  PARQUET_THROW_NOT_OK(pe_id.Finish(&arrays[0]));
  PARQUET_THROW_NOT_OK(stat_id.Finish(&arrays[1]));
  PARQUET_THROW_NOT_OK(name.Finish(&arrays[2]));
  PARQUET_THROW_NOT_OK(time_us.Finish(&arrays[3]));
  PARQUET_THROW_NOT_OK(stat_value.Finish(&arrays[4]));
  PARQUET_THROW_NOT_OK(user_time_s.Finish(&arrays[5]));

  auto batch = arrow::RecordBatch::Make(schema_, arrays[0]->length(), arrays);
  writer_.WriteBatch(batch);
}

MemorySampleBuilder::MemorySampleBuilder(ParquetWriter &writer)
    : writer_(writer), schema_(charmvz::schema::memory_sample()) {}

void MemorySampleBuilder::Append(const MemorySample &sample) {
  PARQUET_THROW_NOT_OK(pe_id.Append(sample.pe_id));
  PARQUET_THROW_NOT_OK(time_us.Append(sample.time_us));
  PARQUET_THROW_NOT_OK(bytes.Append(sample.bytes));
  TryFlush();
}

void MemorySampleBuilder::Flush() {
  if (pe_id.length() == 0)
    return;
  std::vector<std::shared_ptr<arrow::Array>> arrays(3);
  PARQUET_THROW_NOT_OK(pe_id.Finish(&arrays[0]));
  PARQUET_THROW_NOT_OK(time_us.Finish(&arrays[1]));
  PARQUET_THROW_NOT_OK(bytes.Finish(&arrays[2]));

  auto batch = arrow::RecordBatch::Make(schema_, arrays[0]->length(), arrays);
  writer_.WriteBatch(batch);
}

} // namespace charmvz::builders
