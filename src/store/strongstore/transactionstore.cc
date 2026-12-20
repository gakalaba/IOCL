/***********************************************************************
 *
 * store/strongstore/transactionstore.cc:
 *
 * Copyright 2022 Jeffrey Helt, Matthew Burke, Amit Levy, Wyatt Lloyd
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy,
 * modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 **********************************************************************/
#include "store/strongstore/transactionstore.h"
#include "lib/protocol_trace.h"

#include <algorithm>

namespace strongstore
{

    TransactionStore::TransactionStore(int this_shard, Consistency c, const TrueTime &tt)
        : this_shard_{this_shard}, consistency_{c}, tt_{tt} {
            pending_rw_slots_ = new SlotPool<PendingRWTransaction>(30000);
        }

    TransactionStore::~TransactionStore() {
        delete pending_rw_slots_;
    }

    bool TransactionStore::PendingRWTransaction::HasParticipantOK(int participant) const {
        return (ok_participants_mask_ & (1ULL << participant)) != 0;
    }

    void TransactionStore::PendingRWTransaction::MarkParticipantOK(int participant) {
        uint64_t bit = (1ULL << participant);
        if ((ok_participants_mask_ & bit) == 0) {
            ok_participants_mask_ |= bit;
            ok_participants_count_++;
        }
    }

    void TransactionStore::PendingRWTransaction::StartGet(const TransportAddress &remote,
                                                          const std::string &key, bool for_update)
    {
        if (!client_addr_)
        {
            client_addr_.reset(remote.clone());
        }

        transaction_.addReadSet(key, Timestamp());

        if (for_update)
        {
            transaction_.addWriteSet(key, key);
        }
    }

    void TransactionStore::PendingRWTransaction::StartCoordinatorPrepare(const Timestamp &start_ts, int coordinator,
                                                                         const std::vector<int> &participants,
                                                                         const Transaction &transaction,
                                                                         const Timestamp &nonblock_ts)
    {
        ASSERT(participants.size() > 0);

        start_ts_ = start_ts;
        participants_ = participants;
        transaction_.add_read_write_sets(transaction);
        transaction_.set_start_time(transaction.start_time());
        prepare_ts_ = std::max(prepare_ts_, start_ts);
        Debug("Updating nonblock ts: %lu to %lu", nonblock_ts_.getTimestamp(), nonblock_ts.getTimestamp());
        nonblock_ts_ = std::max(nonblock_ts_, nonblock_ts);

        if (coordinator_ == -1)
        {
            coordinator_ = coordinator;
        }
        else
        {
            ASSERT(coordinator_ == coordinator);
        }

        std::size_t n = participants_.size();
        std::size_t ok = ok_participants_count_;
        if (ok == n - 1)
        {
            state_ = PREPARING;
        }
        else
        {
            state_ = WAIT_PARTICIPANTS;
        }
    }

    void TransactionStore::PendingRWTransaction::FinishCoordinatorPrepare(const Timestamp &prepare_ts)
    {
        prepare_ts_ = std::max(prepare_ts_, prepare_ts);
        commit_ts_ = prepare_ts_;
        state_ = COMMITTING;
    }

    void TransactionStore::PendingRWTransaction::StartParticipantPrepare(int coordinator,
                                                                         const Transaction &transaction,
                                                                         const Timestamp &nonblock_ts)
    {
        if (coordinator_ == -1)
        {
            coordinator_ = coordinator;
        }
        else
        {
            ASSERT(coordinator_ == coordinator);
        }

        transaction_.add_read_write_sets(transaction);
        Debug("Setting nonblock ts: %lu", nonblock_ts.getTimestamp());
        nonblock_ts_ = nonblock_ts;
        state_ = PREPARING;
    }

    void TransactionStore::PendingRWTransaction::SetParticipantPrepareTimestamp(const Timestamp &prepare_ts)
    {
        prepare_ts_ = prepare_ts;
    }

    void TransactionStore::PendingRWTransaction::FinishParticipantPrepare()
    {
        state_ = PREPARED;
    }

    void TransactionStore::AbortTombstone(uint64_t transaction_id)
    {
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_ABORT, NOT_FOUND);
#endif
        aborted_.insert(transaction_id);
    }

    void TransactionStore::PendingRWTransaction::ReceivePrepareOK(int coordinator, int participant,
                                                                  const Timestamp &prepare_ts,
                                                                  const Timestamp &nonblock_ts)
    {
        if (coordinator_ == -1)
        {
            coordinator_ = coordinator;
        }
        else
        {
            ASSERT(coordinator_ == coordinator);
        }

        prepare_ts_ = std::max(prepare_ts_, prepare_ts);
        Debug("Updating nonblock ts: %lu to %lu", nonblock_ts_.getTimestamp(), nonblock_ts.getTimestamp());
        nonblock_ts_ = std::max(nonblock_ts_, nonblock_ts);
        MarkParticipantOK(participant);

        std::size_t n = participants_.size();
        std::size_t ok = ok_participants_count_;
        if (n == 0 || ok != n - 1)
        {
            state_ = WAIT_PARTICIPANTS;
        }
        else
        {
            state_ = PREPARING;
        }
    }

    /*
    void TransactionStore::PendingROTransaction::StartRO(const std::unordered_set<std::string> &keys,
                                                         const Timestamp &min_ts,
                                                         const Timestamp &commit_ts,
                                                         uint64_t n_conflicts)
    {
        keys_.insert(keys.begin(), keys.end());
        min_ts_ = min_ts;
        commit_ts_ = commit_ts;
        n_conflicts_ = n_conflicts;
        if (n_conflicts_ == 0)
        {
            state_ = COMMITTING;
        }
        else
        {
            state_ = PREPARE_WAIT;
        }
    }
    */

    size_t TransactionStore::StartGet(uint64_t transaction_id, const TransportAddress &remote, const std::string &key, bool for_update)
    {
        PendingRWTransaction &pt = pending_rw_slots_->AllocIfNotPresent(transaction_id);
        size_t idx = pt.AddNewParallelGetKey(key);
        // the parallel get is initialized as READING, the transaction overall is initialized as PARALLEL_READING

        ASSERT(pt.state() == PARALLEL_READING);

        pt.StartGet(remote, key, for_update);
        return idx;
    }

    void TransactionStore::FinishGet(uint64_t transaction_id, size_t idx)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING);
        auto &parallel_get = pt.ParallelGets()[idx];
        ASSERT(parallel_get.state == READING);
    }

    void TransactionStore::AbortGet(uint64_t transaction_id, const std::string &key)
    {
        Panic("Don't think we should be able to enter this case without WaitDie implemented??");
        (void)key;
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == READING ||
               pt.state() == READ_WAIT);

#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_ABORT, pt.state());
#endif
        pending_rw_slots_->FreeByKey(transaction_id);
        pt.clear();
        aborted_.insert(transaction_id);
    }

    void TransactionStore::ShowAllTxns()
    {
        Notice("---- Showing all transactions in TransactionStore ----");
        // for (auto &p : pending_rw_)
        // {
        //     Notice("RW Transaction %lu: state %d", p.first, p.second.state());
        //     for (auto &q : p.second.ParallelGets()) {
        //         Notice("    Key %s: state %d", q.key.c_str(), q.state);
        //     }
        // }
        // for (auto &p : pending_ro_)
        // {
        //     Notice("RO Transaction %lu: state %d", p.first, p.second.state());
        // }
        Notice("Committed transactions:");
        for (auto &t : committed_)
        {
            Notice("%lu", t);
        }
        Notice("Aborted transactions:");
        for (auto &t : aborted_)
        {
            Notice("%lu", t);
        }
        Notice("-----------------------------------------------------");
    }

    void TransactionStore::PauseGet(uint64_t transaction_id, size_t idx)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING);
        auto &parallel_get = pt.ParallelGets()[idx];
        ASSERT(parallel_get.state == READING);
        parallel_get.state = READ_WAIT;
        pt.n_waiting_gets_++;
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_GET_WAIT, idx, pt.n_waiting_gets_, 0, &parallel_get.key);
#endif
    }

    TransactionState TransactionStore::ContinueGet(uint64_t transaction_id, size_t idx)
    {
        if (aborted_.count(transaction_id) > 0)
        {
#ifdef ENABLE_PROTOCOL_TRACE
            RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_GET_ABORT, idx);
#endif
            return ABORTED;
        }
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING);
        auto &parallel_get = pt.ParallelGets()[idx];
        ASSERT(parallel_get.state == READ_WAIT);
        parallel_get.state = READING;
        pt.n_waiting_gets_--;
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_GET_RESUME, idx, pt.n_waiting_gets_);
#endif
        return parallel_get.state;
    }

    TransactionState TransactionStore::StartCoordinatorPrepare(uint64_t transaction_id, const Timestamp &start_ts,
                                                               int coordinator, const std::vector<int> &participants,
                                                               const Transaction &transaction,
                                                               const Timestamp &nonblock_ts)
    {
        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        PendingRWTransaction &pt = pending_rw_slots_->AllocIfNotPresent(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING || pt.state() == WAIT_PARTICIPANTS);
        // Also want to make sure all the reads are done
        ASSERT(pt.n_waiting_gets_ == 0);

        Debug("[%lu] Coordinator: StartTransaction %lu.%lu", transaction_id, start_ts.getTimestamp(), start_ts.getID());

        pt.StartCoordinatorPrepare(start_ts, coordinator, participants, transaction, nonblock_ts);

        return pt.state();
    }

    void TransactionStore::FinishCoordinatorPrepare(uint64_t transaction_id, const Timestamp &prepare_ts)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARING);
        pt.FinishCoordinatorPrepare(prepare_ts);
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_PREPARE_ACQUIRED, 1);
#endif
    }

    TransactionState TransactionStore::StartParticipantPrepare(uint64_t transaction_id, int coordinator,
                                                               const Transaction &transaction, const Timestamp &nonblock_ts)
    {
        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        PendingRWTransaction &pt = pending_rw_slots_->AllocIfNotPresent(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING);
        // Also want to make sure all the reads are done
        ASSERT(pt.n_waiting_gets_ == 0);

        Debug("[%lu] Participant prepare", transaction_id);

        pt.StartParticipantPrepare(coordinator, transaction, nonblock_ts);

        return pt.state();
    }

    void TransactionStore::SetParticipantPrepareTimestamp(uint64_t transaction_id, const Timestamp &prepare_ts)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARING);

        pt.SetParticipantPrepareTimestamp(prepare_ts);
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_PREPARE_ACQUIRED, 0);
#endif
    }

    TransactionState TransactionStore::FinishParticipantPrepare(uint64_t transaction_id)
    {
        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARING);

        pt.FinishParticipantPrepare();

        return pt.state();
    }

    TransactionState TransactionStore::GetRWTransactionState(uint64_t transaction_id)
    {
        if (committed_.count(transaction_id) > 0)
        {
            return COMMITTED;
        }

        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        if (!pending_rw_slots_->ContainsKey(transaction_id))
        {
            return NOT_FOUND;
        } else {
            return pending_rw_slots_->GetByKey(transaction_id).state();
        }
    }

    /*
    TransactionState TransactionStore::GetROTransactionState(uint64_t transaction_id)
    {
        if (committed_.count(transaction_id) > 0)
        {
            return COMMITTED;
        }

        ASSERT(aborted_.count(transaction_id) == 0);

        auto search = pending_ro_.find(transaction_id);
        if (search == pending_ro_.end())
        {
            return NOT_FOUND;
        }
        else
        {
            return search->second.state();
        }
    }
    */

    const Timestamp &TransactionStore::GetStartTimestamp(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).start_ts();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const std::vector<int> &TransactionStore::GetParticipants(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).participants();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const size_t TransactionStore::GetNumParticipants(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).participants().size();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const Timestamp &TransactionStore::GetNonBlockTimestamp(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).nonblock_ts();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const Transaction &TransactionStore::GetTransaction(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).transaction();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    int TransactionStore::GetCoordinator(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).coordinator();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    std::shared_ptr<TransportAddress> TransactionStore::GetClientAddr(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).client_addr();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const Timestamp &TransactionStore::GetPrepareTimestamp(uint64_t transaction_id)
    {
        return pending_rw_slots_->GetByKey(transaction_id).prepare_ts();
        // THIS IS A CASE WHERE WE WANT THE EXISTENCE ASSERTS!!
    }

    const Timestamp &TransactionStore::GetRWCommitTimestamp(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == COMMITTING);
        return pt.commit_ts();
    }

    /*
    const Timestamp &TransactionStore::GetROCommitTimestamp(uint64_t transaction_id)
    {
        PendingROTransaction &pt = pending_ro_[transaction_id];
        ASSERT(pt.state() == COMMITTING);
        return pt.commit_ts();
    }

    const std::unordered_set<std::string> &TransactionStore::GetROKeys(uint64_t transaction_id)
    {
        PendingROTransaction &pt = pending_ro_[transaction_id];
        ASSERT(pt.state() == COMMITTING);
        return pt.keys();
    }
    */

    void TransactionStore::AbortPrepare(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARING ||
               pt.state() == PREPARE_WAIT ||
               pt.state() == WAIT_PARTICIPANTS);

#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_ABORT, pt.state());
#endif
        pending_rw_slots_->FreeByKey(transaction_id);
        pt.clear();
        aborted_.insert(transaction_id);
    }

    void TransactionStore::PausePrepare(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARING);
        ASSERT(pt.wait_start() == 0);

        pt.set_state(PREPARE_WAIT);
#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_PREPARE_WAIT, 0);
#endif
        pt.set_wait_start(tt_.Now().mid());
    }

    TransactionState TransactionStore::ContinuePrepare(uint64_t transaction_id)
    {
        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        if (pt.state() == PREPARE_WAIT)
        {
            pt.set_state(PREPARING);
#ifdef ENABLE_PROTOCOL_TRACE
            RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_PREPARE_RECHECK, 0);
#endif

            uint64_t diff = tt_.Now().mid() - pt.wait_start();
            pt.advance_nonblock_ts(diff);
            pt.set_wait_start(0);
            Debug("[%lu] Advancing nonblock ts by %lu micros: %lu", transaction_id, diff, pt.nonblock_ts().getTimestamp());
        }

        return pt.state();
    }

    TransactionState TransactionStore::CoordinatorReceivePrepareOK(uint64_t transaction_id, int participant,
                                                                   const Timestamp &prepare_ts,
                                                                   const Timestamp &nonblock_ts)
    {
        if (aborted_.count(transaction_id) > 0)
        {
            return ABORTED;
        }

        PendingRWTransaction &pt = pending_rw_slots_->AllocIfNotPresent(transaction_id);
        ASSERT(pt.state() == PARALLEL_READING || pt.state() == WAIT_PARTICIPANTS);
        // Also want to make sure all the reads are done
        ASSERT(pt.n_waiting_gets_ == 0);
        pt.ReceivePrepareOK(this_shard_, participant, prepare_ts, nonblock_ts);

        return pt.state();
    }

    TransactionState TransactionStore::ParticipantReceivePrepareOK(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == PREPARED);

        pt.set_state(COMMITTING);

        return pt.state();
    }

    void TransactionStore::Commit(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() == COMMITTING);

#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_COMMIT, 0);
#endif
        pending_rw_slots_->FreeByKey(transaction_id);
        pt.clear();
        committed_.insert(transaction_id);
    }

    void TransactionStore::Abort(uint64_t transaction_id)
    {
        PendingRWTransaction &pt = pending_rw_slots_->GetByKey(transaction_id);
        ASSERT(pt.state() != COMMITTING &&
               pt.state() != COMMITTED &&
               pt.state() != ABORTED);

#ifdef ENABLE_PROTOCOL_TRACE
        RECORD_PROTOCOL_EVENT(transaction_id, SPANNER_ABORT, pt.state());
#endif
        pending_rw_slots_->FreeByKey(transaction_id); // delete the underlying transaction object
        pt.clear();
        aborted_.insert(transaction_id);
    }

    /*
    void TransactionStore::NotifyROs(std::unordered_set<uint64_t> &ros)
    {
        for (auto it = ros.begin(); it != ros.end();)
        {
            ASSERT(pending_ro_.find(*it) != pending_ro_.end());
            PendingROTransaction &pt = pending_ro_[*it];
            pt.decr_conflicts();

            if (pt.n_conflicts() > 0)
            {
                it = ros.erase(it);
            }
            else
            {
                it++;
            }
        }
    }


    TransactionFinishResult TransactionStore::Commit(uint64_t transaction_id)
    {
        // Debug("[%lu] COMMIT", transaction_id);

        TransactionFinishResult r;

        PendingRWTransaction &pt = pending_rw_[transaction_id];
        ASSERT(pt.state() == COMMITTING);

        r.notify_ros = std::move(pt.waiting_ros());
        NotifyROs(r.notify_ros);

        r.notify_slow_path_ros = std::move(pt.slow_path_ros());

        pending_rw_.erase(transaction_id);
        committed_.insert(transaction_id);

        return r;
    }

    TransactionFinishResult TransactionStore::Abort(uint64_t transaction_id)
    {
        // Debug("[%lu] ABORT", transaction_id);

        TransactionFinishResult r;

        PendingRWTransaction &pt = pending_rw_[transaction_id];
        ASSERT(pt.state() != COMMITTING &&
               pt.state() != COMMITTED &&
               pt.state() != ABORTED);

        r.notify_ros = std::move(pt.waiting_ros());
        NotifyROs(r.notify_ros);

        r.notify_slow_path_ros = std::move(pt.slow_path_ros());

        pending_rw_.erase(transaction_id); // delete the underlying transaction object
        aborted_.insert(transaction_id);

        return r;
    }


    TransactionState TransactionStore::StartRO(uint64_t transaction_id,
                                               const std::unordered_set<std::string> &keys,
                                               const Timestamp &min_ts,
                                               const Timestamp &commit_ts)
    {
        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == PREPARING);

        uint64_t n_skipped = 0;
        uint64_t n_conflicts = 0;

        ASSERT(min_ts < commit_ts);

        for (auto &p : pending_rw_)
        {
            PendingRWTransaction &rw = p.second;

            if (rw.state() != PREPARING &&
                rw.state() != PREPARED &&
                rw.state() != COMMITTING)
            {
                continue;
            }

            if (commit_ts < rw.prepare_ts())
            {
                Debug("[%lu] Not waiting for prepared transaction (prepare): %lu < %lu",
                      transaction_id, commit_ts.getTimestamp(),
                      rw.prepare_ts().getTimestamp());
                continue;
            }

            const Transaction &transaction = rw.transaction();
            for (auto &w : transaction.getWriteSet())
            {
                if (keys.count(w.first) != 0)
                {
                    Debug("%lu conflicts with %lu", transaction_id, p.first);
                    if (consistency_ == Consistency::RSS &&
                        min_ts < rw.prepare_ts() && commit_ts < rw.nonblock_ts())
                    {
                        Debug("[%lu] Not waiting for prepared transaction (nonblock): %lu < %lu",
                              transaction_id, commit_ts.getTimestamp(),
                              rw.nonblock_ts().getTimestamp());

                        ro.add_skipped_rw(p.first);
                        rw.add_slow_path_ro(transaction_id);
                        n_skipped += 1;
                    }
                    else
                    {
                        rw.add_waiting_ro(transaction_id);
                        n_conflicts += 1;
                    }

                    break;
                }
            }
        }

        ro.StartRO(keys, min_ts, commit_ts, n_conflicts);

        return ro.state();
    }

    void TransactionStore::ContinueRO(uint64_t transaction_id)
    {
        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == PREPARE_WAIT);

        ro.set_state(COMMITTING);
    }

    uint64_t TransactionStore::GetRONumberSkipped(uint64_t transaction_id)
    {
        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == PREPARE_WAIT || ro.state() == COMMITTING);

        return ro.skipped_rws().size();
    }

    std::vector<PreparedTransaction> TransactionStore::GetROSkippedRWTransactions(uint64_t transaction_id)
    {
        ASSERT(consistency_ == RSS);

        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == COMMITTING);

        std::vector<PreparedTransaction> skipped;

        for (uint64_t rw : ro.skipped_rws())
        {
            TransactionState s = GetRWTransactionState(rw);
            if (s == PREPARING || s == PREPARED || s == COMMITTING)
            {
                auto search = pending_rw_.find(rw);
                ASSERT(search != pending_rw_.end());
                PendingRWTransaction &prw = search->second;

                ASSERT(ro.min_ts() < prw.prepare_ts() && ro.commit_ts() < prw.nonblock_ts());

                const std::unordered_set<std::string> &keys = ro.keys();
                bool first = true;
                for (auto &w : prw.transaction().getWriteSet())
                {
                    if (keys.count(w.first) > 0)
                    {
                        if (first)
                        {
                            skipped.emplace_back(rw, prw.prepare_ts());
                            first = false;
                        }

                        skipped.back().add_write_set(w);
                    }
                }
            }
        }

        return skipped;
    }

    void TransactionStore::StartROSlowPath(uint64_t transaction_id)
    {
        ASSERT(consistency_ == RSS);

        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == COMMITTING);

        ro.set_state(SLOW_PATH);
    }

    void TransactionStore::FinishROSlowPath(uint64_t transaction_id)
    {
        ASSERT(consistency_ == RSS);

        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == SLOW_PATH);

        ro.set_state(COMMITTED);
        pending_ro_.erase(transaction_id);
        committed_.insert(transaction_id);
    }

    void TransactionStore::CommitRO(uint64_t transaction_id)
    {
        PendingROTransaction &ro = pending_ro_[transaction_id];
        ASSERT(ro.state() == COMMITTING);

        ro.set_state(COMMITTED);
        pending_ro_.erase(transaction_id);
        committed_.insert(transaction_id);
    }
    */

} // namespace strongstore
