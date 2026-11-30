//=============================================================================
//
//  Copyright (c) Kitware, Inc.
//  All rights reserved.
//  See LICENSE.txt for details.
//
//  This software is distributed WITHOUT ANY WARRANTY; without even
//  the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
//  PURPOSE.  See the above copyright notice for more information.
//
//=============================================================================
#include "smtk/extension/paraview/job/Registrar.h"

#include "smtk/extension/paraview/job/ArtifactStageTracker.h"
#include "smtk/extension/paraview/job/pqArtifacts.h"
#include "smtk/extension/paraview/job/pqJobRunnerView.h"
#include "smtk/extension/paraview/server/vtkSMTKSettings.h"
#include "smtk/extension/qt/job/ContainerQueue.h"

#include "smtk/attribute/ComponentItem.h"
#include "smtk/job/Manager.h"
#include "smtk/job/Queue.h"

#include "vtkCommand.h"
#include "vtkSmartPointer.h"

#include <QCoreApplication>
#include <QTimer>
#include <QVariant>

#include <map>

using namespace smtk::string::literals;

namespace smtk
{
namespace extension
{
namespace paraview
{
namespace job
{
namespace
{

// Each manager collection owns its own queue and its subscription to applied settings.
class ContainerQueueRegistration
{
public:
  explicit ContainerQueueRegistration(const smtk::common::Managers::Ptr& managers)
    : m_managers(managers)
    , m_jobs(managers->get<smtk::job::Manager::Ptr>())
    , m_settings(vtkSMTKSettings::GetInstance())
  {
    m_update.setSingleShot(true);
    QObject::connect(&m_update, &QTimer::timeout, [this]() { this->applySettings(); });
    // The settings proxy writes saved and applied preferences here. Pending edits
    // stay in the proxy.
    m_observer = m_settings->AddObserver(
      vtkCommand::ModifiedEvent, this, &ContainerQueueRegistration::settingsModified);
  }

  ~ContainerQueueRegistration()
  {
    m_update.stop();
    m_settings->RemoveObserver(m_observer);
    if (auto jobs = m_jobs.lock(); jobs && m_queue)
    {
      jobs->queues().unmanage(m_queue);
    }
  }

  void applySettings()
  {
    const auto engine = QString::fromUtf8(m_settings->GetContainerEnginePath());
    smtk::job::Manager::Ptr jobs;
    if (auto managers = m_managers.lock(); !m_queue && managers)
    {
      jobs = managers->get<smtk::job::Manager::Ptr>();
      m_queue = smtk::qt::job::ContainerQueue::createOrRestore<smtk::qt::job::ContainerQueue>(
        /* name */ "container_queue",
        /* description */
        R"(A queue that runs each of its jobs in a container hosted by the local machine.)",
        /* location */ "localhost",
        /* maximum job size */ -1,
        /* capability tags */ { "container"_token, "bash"_token, "local"_token },
        engine.toStdString(),
        /* remove queue on destruction */ false,
        smtk::common::UUID("d865c244-55c1-4b37-8d91-e179196db51a"),
        /* root job directory */ {},
        /* docker UID */ -1,
        /* docker GID */ -1,
        managers->get<smtk::resource::Manager::Ptr>(),
        managers->get<smtk::operation::Manager::Ptr>(),
        jobs);
    }
    if (!m_queue)
    {
      // Keep observing settings so a valid engine path can enable the queue later.
      return;
    }
    // Apply the root explicitly to initialize the runtime mount path even when
    // the queue's database already records it. Changing the root can launch the engine.
    m_queue->setProperty("engineExecutable", engine);
    m_queue->setProperty(
      "rootJobDirectory", QString::fromUtf8(m_settings->GetProjectsRootFolder()));
    if (jobs && jobs->queues().manage(m_queue))
    {
      jobs->activeQueue().switchTo(m_queue.get());
    }
  }

private:
  void settingsModified()
  {
    if (QCoreApplication::instance())
    {
      // The proxy can modify each setting separately. Coalesce the notifications
      // so machine setup uses the engine and root from the same settings update.
      m_update.start(0);
    }
    else
    {
      this->applySettings();
    }
  }

  std::weak_ptr<smtk::common::Managers> m_managers;
  std::weak_ptr<smtk::job::Manager> m_jobs;
  vtkSmartPointer<vtkSMTKSettings> m_settings;
  unsigned long m_observer;
  std::shared_ptr<smtk::qt::job::ContainerQueue> m_queue;
  QTimer m_update;
};

// Observe completion independently of the lifetime of any task's view.
std::map<smtk::operation::Manager*, smtk::operation::Observers::Key> g_artifactObservers;

void observeJobArtifacts(const smtk::operation::Manager::Ptr& operationManager)
{
  if (g_artifactObservers.find(operationManager.get()) == g_artifactObservers.end())
  {
    // The observer owns tracking for this manager, independently of task views.
    // Observe all modified-job results, not just JobUpdated: ScheduleJob also
    // modifies jobs and must reset tracking when a UUID is reused for another run.
    auto tracker = std::make_shared<detail::ArtifactStageTracker>();
    g_artifactObservers.emplace(
      operationManager.get(),
      operationManager->observers().insert(
        [tracker](
          const smtk::operation::Operation&,
          smtk::operation::EventType event,
          smtk::operation::Operation::Result result) {
          if (event == smtk::operation::EventType::DID_OPERATE)
          {
            for (const auto& component : *result->findComponent("modified"))
            {
              auto job = std::dynamic_pointer_cast<smtk::job::Job>(component);
              if (job)
              {
                const auto stages = tracker->update(*job);
                if (stages.first < stages.second)
                {
                  pqArtifacts::instance()->reload(*job, stages.first, stages.second);
                }
              }
            }
            for (const auto& component : *result->findComponent("expunged"))
            {
              if (auto job = std::dynamic_pointer_cast<smtk::job::Job>(component))
              {
                tracker->erase(job->id());
              }
            }
          }
          return 0;
        },
        0,
        false,
        "Reload artifacts as job stages complete."));
  }
}

} // anonymous namespace

void Registrar::registerTo(const smtk::common::Managers::Ptr& managers)
{
  auto resourceManager = managers->get<smtk::resource::Manager::Ptr>();
  auto operationManager = managers->get<smtk::operation::Manager::Ptr>();
  auto jobManager = managers->get<smtk::job::Manager::Ptr>();
  if (!resourceManager || !operationManager || !jobManager)
  {
    smtkErrorMacro(
      smtk::io::Logger::instance(), "Missing managers. Cannot restore container_queue.");
    return;
  }

  observeJobArtifacts(operationManager);
  auto& registration = managers->get<std::shared_ptr<ContainerQueueRegistration>>();
  if (!registration)
  {
    registration = std::make_shared<ContainerQueueRegistration>(managers);
    // Try the current settings immediately so startup code can use an available queue.
    registration->applySettings();
  }
}

void Registrar::unregisterFrom(const smtk::common::Managers::Ptr& managers)
{
  if (auto operationManager = managers->get<smtk::operation::Manager::Ptr>())
  {
    g_artifactObservers.erase(operationManager.get());
  }
  managers->erase<std::shared_ptr<ContainerQueueRegistration>>();
}

void Registrar::registerTo(const smtk::view::Manager::Ptr& viewManager)
{
  viewManager->viewWidgetFactory().registerType<pqJobRunnerView>();
  viewManager->viewWidgetFactory().addAlias<pqJobRunnerView>("JobRunner");
}

void Registrar::unregisterFrom(const smtk::view::Manager::Ptr& viewManager)
{
  viewManager->viewWidgetFactory().unregisterType<pqJobRunnerView>();
  viewManager->viewWidgetFactory().unregisterType("JobRunner");
}

void Registrar::registerTo(const smtk::job::Manager::Ptr& jobManager)
{
  (void)jobManager;
}

void Registrar::unregisterFrom(const smtk::job::Manager::Ptr& jobManager)
{
  (void)jobManager;
}

} // namespace job
} // namespace paraview
} // namespace extension
} // namespace smtk
