#pragma once
#include "mtp/library.h"

namespace phoneshrink::mtp {
enum class WriteFormat { Mp4, Jpeg, Png };

// Construct beside Library and before Queue on their owning thread.
class TransactionWriter final : public queue::MtpWriter {
public:
    explicit TransactionWriter(Library &,bool writable=true);
    ~TransactionWriter() override;
    // Display-only check for a scanned row, before native identity is acquired.
    bool permitsBrowse(const MtpDeviceRef &,const MtpSnapshot &,MediaKind) const;
    bool accepts(const MtpDeviceRef &,const MtpSnapshot &,MediaKind) const override;
    void stop() override;
    using queue::MtpWriter::run;
    void run(queue::MtpWriteRequest,Record,Done,Phase) override;
    void runTracked(queue::MtpWriteRequest,Record,Done,Phase,Progress,PublishIntent) override;
    QString copyIssue(const MtpOrigin &,const QString &) const override;
    bool permitsCopyBrowse(const MtpOrigin &) const;
    using queue::MtpWriter::publish;
    void publish(const queue::Job &,std::shared_ptr<queue::VerifiedFile>,std::shared_ptr<queue::VerifiedFile>,
                 PublishRecord,PublishDone,Phase,PublishIntent={}) override;
    void publishTracked(const queue::Job &,std::shared_ptr<queue::VerifiedFile>,std::shared_ptr<queue::VerifiedFile>,
                        PublishRecord,PublishDone,Phase,PublishIntent,Progress) override;
private:
    bool permitted(const MtpDeviceRef &,const MtpSnapshot &,MediaKind,bool confirmed) const;
    Library &library;
    const bool writable;
    const std::shared_ptr<Ticket> operation=std::make_shared<Ticket>();
    const std::shared_ptr<std::atomic_bool> activeMutated=std::make_shared<std::atomic_bool>(false);
    const std::shared_ptr<std::atomic_bool> alive=std::make_shared<std::atomic_bool>(true);
};
}
