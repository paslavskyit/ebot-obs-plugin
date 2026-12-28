#pragma once
#include <atomic>
#include <list>
#include <memory>
#include <thread>
#include <utility>

namespace ebot {

// Старі відповіді тримають маркер, тож новий сеанс чи док має іншу адресу.
// Доступ серіалізує UI-потік або mutex_ релею.
class Lifetime {
public:
	struct Tag {};
	using Id = std::shared_ptr<const Tag>;
	Id begin() { return id_ = std::make_shared<Tag>(); }
	void end() { id_.reset(); }
	bool active() const { return bool(id_); }
	bool accepts(const Id &id) const { return id && id == id_; }

private:
	Id id_;
};

// Запуск і завершення лише з UI-потоку. Працівники не чекають UI.
class BackgroundTasks {
public:
	template<typename F> void launch(F work)
	{
		if (closed_)
			return;
		for (auto it = jobs_.begin(); it != jobs_.end();) {
			if (it->done) {
				it->thread.join();
				it = jobs_.erase(it);
			} else {
				++it;
			}
		}
		auto &job = jobs_.emplace_back();
		job.thread = std::thread([&job, work = std::move(work)] {
			work();
			job.done = true;
		});
	}

	void close()
	{
		closed_ = true;
		for (auto &job : jobs_)
			job.thread.join();
		jobs_.clear();
	}

private:
	struct Job {
		std::thread thread;
		std::atomic<bool> done{false};
	};
	std::list<Job> jobs_;
	bool closed_ = false;
};

} // namespace ebot
